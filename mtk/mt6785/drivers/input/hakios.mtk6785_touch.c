/*
 * The touch screen of the Redmi Note 10S (`rosemary`): a FocalTech FT5452 on I2C0 at 0x38,
 * as a source of touches for /dev/hakios-touch (sys/hakios.input.h). Only with boot-arg
 * touchscreen=2: every address below belongs to this phone.
 *
 * Android's device tree says where it is (mediatek/mt6785.dts, rosemary's cust.dtsi and
 * touchscreen.dtsi):
 *   touch@0               focaltech,fts at 0x38 on i2c0 (0x11007000, DMA 0x11000080), clock-div 5
 *   focaltech,irq-gpio    GPIO1, active low (vendor uses falling-edge EINT; we sample the level)
 *   focaltech,reset-gpio  GPIO2, low to hold the chip in reset
 *   vtouch-supply         MT6360 LDO2 ("VTP", 2.8 V) on i2c5 (0x11016000) at 0x64 -- the LDO
 *                         bank's own address, not the PMIC's 0x34; its registers carry a CRC8
 *   focaltech,display-coords 0 0 1079 2399, focaltech,max-touch-number 10
 *
 * The chip keeps its firmware in its own flash: unlike the MT6768's TD4160 there is nothing for
 * the loader to load. After a reset it reports on its own, a 63-byte frame per interrupt.
 *
 * There is no clock, pin or i2c framework in this kernel, so the driver reaches the registers
 * itself:
 *   clocks  i2c_sel in topckgen from clk26m (the mux's parent 0); its gate bit 7 is active low,
 *           so the clock is let through by writing the bit to the CLR register. The three infra
 *           gates: I2C0 bit 11 in infra0, AP_DMA bit 18 in infra1, I2C5 bit 18 in infra2. Each is
 *           enabled by writing its bit to CLR (clk-gate.c: mtk_clk_gate_ops_setclr).
 *   pins    GPIO51/52 and 28/29 at function 1 (SCL0/SDA0, SCL5/SDA5), GPIO1 input with a pull-up,
 *           GPIO2 output. On the MT6785 the mode register is written through the "race free"
 *           MWR register at +0xc of each eight-pin group, with bit 3 set as the write enable
 *           (pinctrl-mtk-common-v2.c: mtk_hw_set_mode_race_free, race_free_access = true).
 *   i2c     the controller in FIFO mode for eight bytes or fewer, and its AP-DMA for the report
 *           read; no interrupts, the status register is polled. "ver 2" register offsets.
 *   chip    a report is register 0x00 read as 63 bytes; the chip id is 0x54 0x52 in 0xA3/0x9F
 *
 * Register layouts: the MTK 4.14 i2c driver (drivers/i2c/busses/i2c-mtk.c, i2c-mtk.h -- ver 2
 * offsets), the MT6360 LDO bank's protocol (drivers/misc/mediatek/pmic/mt6360/ldo/mt6360_ldo_i2c.c,
 * crc8_populate_msb(table, 0x7)), the chip's report (drivers/input/touchscreen/FT3518/
 * focaltech_core.c), and the pins (drivers/pinctrl/mediatek/pinctrl-mt6785.c). AGENTS.md §7.4 has the
 * table with the sources.
 *
 * Pin direction, clock setup and protocol helpers are in hakios.mtk6785_touch_hw.c; report parsing
 * and full-panel coordinate mapping are in hakios.mtk6785_touch_frame.c.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <stdarg.h>

#include "hakios.mtk6785.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern ppnum_t pmap_find_phys(pmap_t map, addr64_t va);
extern void loader_log_line(const char *line);

#define GPIO_PHYS       0x10005000
#define IOCFG_LT_PHYS   0x11f20000
#define TOPCKGEN_PHYS   0x10000000
#define INFRACFG_PHYS   0x10001000
#define I2C0_PHYS       0x11007000
#define I2C0_DMA_PHYS   0x11000080
#define I2C5_PHYS       0x11016000
#define I2C5_DMA_PHYS   0x11000500

static vm_offset_t gpio, iocfg_lt, topckgen, infracfg;
static vm_offset_t dma_buf;             /* the one contiguous buffer the AP-DMA reads and writes */
static addr64_t dma_pa;
static uint64_t i2c_xfer_timeout;

#define DMA_BUF_SIZE         256u
/* Software bound: a 63-byte report takes ~1.5 ms on the wire; the controller allows SCL stretch. */
#define I2C_XFER_TIMEOUT_US  8000u

static inline uint32_t
rd(vm_offset_t base, uint32_t at)
{
	return *(volatile uint32_t *)(base + at);
}

static inline void
wr(vm_offset_t base, uint32_t at, uint32_t value)
{
	*(volatile uint32_t *)(base + at) = value;
}

static inline void
io_sync(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t
mmio_read(void *base, uint32_t at)
{
	return rd((vm_offset_t)base, at);
}

static void
mmio_write(void *base, uint32_t at, uint32_t value)
{
	wr((vm_offset_t)base, at, value);
	io_sync();
}

/* i2c-mtk.c uses 16-bit controller regs, byte FIFO data and 32-bit AP-DMA regs. */
static inline uint16_t
rd16(vm_offset_t base, uint32_t at)
{
	return *(volatile uint16_t *)(base + at);
}

static inline void
wr16(vm_offset_t base, uint32_t at, uint16_t value)
{
	*(volatile uint16_t *)(base + at) = value;
}

/* ---- the i2c controller (i2c-mtk.h, I2C_REGS_OFFSET_V2: this SoC is "ver 2") ---- */

#define I2C_DATA            0x00
#define I2C_SLAVE_ADDR      0x04
#define I2C_INTR_MASK       0x08
#define I2C_INTR_STAT       0x0c
#define I2C_CONTROL         0x10
#define I2C_TRANSFER_LEN    0x14
#define I2C_TRANSAC_LEN     0x18
#define I2C_DELAY_LEN       0x1c
#define I2C_TIMING          0x20
#define I2C_START           0x24
#define I2C_EXT_CONF        0x28
#define I2C_LTIMING         0x2c
#define I2C_HS              0x30
#define I2C_IO_CONFIG       0x34
#define I2C_FIFO_ADDR_CLR   0x38
#define I2C_MCU_INTR        0x40
#define I2C_TRANSFER_LEN_AUX 0x44
#define I2C_CLOCK_DIV       0x48
#define I2C_HW_TIMEOUT      0x4c
#define I2C_SOFTRESET       0x50

#define I2C_TRANSAC_START        1u
#define I2C_INTR_ALL            0x1ffu  /* i2c-mtk.h I2C_INTR_ALL, write-one-to-clear */
#define I2C_FIFO_CLEAR          1u
#define I2C_MCU_INTR_EN         1u
#define I2C_CONTROL_RS          (1u << 1)
#define I2C_CONTROL_DMA_EN      (1u << 2)
#define I2C_CONTROL_DIR_CHANGE  (1u << 4)
#define I2C_CONTROL_DMAACK_EN   (1u << 8)
#define I2C_CONTROL_ASYNC_MODE  (1u << 9)

/* the AP-DMA beside the controller (i2c-mtk.h, DMA_REGS_OFFSET) */
#define DMA_INT_FLAG        0x00
#define DMA_EN              0x08
#define DMA_CON             0x18
#define DMA_TX_MEM_ADDR     0x1c
#define DMA_RX_MEM_ADDR     0x20
#define DMA_TX_LEN          0x24
#define DMA_RX_LEN          0x28
#define DMA_TX_MEM_ADDR2    0x54
#define DMA_RX_MEM_ADDR2    0x58

#define I2C_CLOCK_DIV_5     0x0404  /* mt6785.dts clock-div: (5-1) in both fields */
#define I2C_DELAY_LEN_5SCL  0x000a  /* i2c-mtk.c mt_i2c_do_transfer() */

struct mtk_i2c {
	vm_offset_t regs, dma;
	const struct mtk6785_i2c_timing *timing;
	unsigned id, failures;
	bool ready;
};

static struct mtk_i2c i2c0 = { .id = 0 };
static struct mtk_i2c i2c5 = { .id = 5 };

static void
i2c_delay(unsigned us)
{
	delay(us);
}

/* mt_i2c_init_hw(): soft reset the controller and warm reset this bus's DMA channel only. */
static bool
i2c_init(struct mtk_i2c *bus)
{
	const struct mtk6785_i2c_timing *t = bus->timing;
	const struct mtk6785_touch_mmio dma = { (void *)bus->dma, mmio_read, mmio_write };

	bus->ready = false;
	wr16(bus->regs, I2C_INTR_MASK, 0);
	wr16(bus->regs, I2C_INTR_STAT, I2C_INTR_ALL);
	wr16(bus->regs, I2C_SOFTRESET, 1);
	io_sync();
	wr16(bus->regs, I2C_INTR_MASK, 0);
	wr16(bus->regs, I2C_INTR_STAT, I2C_INTR_ALL);
	wr16(bus->regs, I2C_FIFO_ADDR_CLR, I2C_FIFO_CLEAR);
	wr16(bus->regs, I2C_IO_CONFIG, t->io);
	wr16(bus->regs, I2C_TIMING, t->timing);
	wr16(bus->regs, I2C_LTIMING, t->ltiming);
	wr16(bus->regs, I2C_HS, t->hs);
	wr16(bus->regs, I2C_CLOCK_DIV, I2C_CLOCK_DIV_5);
	wr16(bus->regs, I2C_HW_TIMEOUT, t->hw_timeout);
	wr16(bus->regs, I2C_EXT_CONF, t->ext);
	wr16(bus->regs, I2C_DELAY_LEN, I2C_DELAY_LEN_5SCL);
	io_sync();
	if (!mtk6785_i2c_dma_reset(&dma, i2c_delay) ||
	    (rd16(bus->regs, I2C_START) & I2C_TRANSAC_START)) {
		printf("mtk6785touch: i2c%u failed to reset (start %#x, DMA_EN %#x); transport stopped\n",
		    bus->id, rd16(bus->regs, I2C_START), rd(bus->dma, DMA_EN));
		return false;
	}
	bus->ready = true;
	return true;
}

static uint16_t
i2c_status(void *arg)
{
	const struct mtk_i2c *bus = arg;

	return rd16(bus->regs, I2C_INTR_STAT);
}

static bool
i2c_dma_busy(void *arg)
{
	const struct mtk_i2c *bus = arg;

	return rd(bus->dma, DMA_EN) != 0;
}

static uint64_t
i2c_ticks(__unused void *arg)
{
	return mach_absolute_time();
}

static void
i2c_pause(__unused void *arg)
{
	delay(5);
}

static bool
i2c_failed(struct mtk_i2c *bus, uint8_t addr, const char *reason, uint16_t status)
{
	if (bus->failures++ < 4) {
		printf("mtk6785touch: i2c%u addr %#x %s: status %#x, start %#x, DMA_EN %#x, DMA flag %#x\n",
		    bus->id, addr, reason, status, rd16(bus->regs, I2C_START), rd(bus->dma, DMA_EN),
		    rd(bus->dma, DMA_INT_FLAG));
	}
	i2c_init(bus);
	return false; /* a reset does not make this transfer valid */
}

/*
 * One transfer: `wlen` bytes out and then, with a repeated start, `rlen` bytes in. Eight bytes
 * or fewer go through the FIFO, longer ones through the AP-DMA (the vendor driver's rule:
 * total_len > 8 || msg_aux_len > 8). Polled: the completion bit in INTR_STAT.
 */
static bool
i2c_xfer(struct mtk_i2c *bus, uint8_t addr, const uint8_t *write, uint32_t wlen,
    uint8_t *read, uint32_t rlen)
{
	bool dma = wlen > 8 || rlen > 8;
	bool wrrd = wlen != 0 && rlen != 0;
	uint16_t status, control;
	const struct mtk6785_i2c_poll poll = {
		.context = bus, .status = i2c_status, .dma_busy = dma ? i2c_dma_busy : NULL,
		.ticks = i2c_ticks, .pause = i2c_pause, .timeout = i2c_xfer_timeout,
	};
	static bool dma_setup_shown = false;

	if (!bus->ready || (wlen == 0 && rlen == 0) || wlen > DMA_BUF_SIZE || rlen > DMA_BUF_SIZE ||
	    (wlen != 0 && write == NULL) || (rlen != 0 && read == NULL)) {
		return false;
	}
	if ((rd16(bus->regs, I2C_START) & I2C_TRANSAC_START) || (dma && i2c_dma_busy(bus))) {
		return i2c_failed(bus, addr, "still busy", i2c_status(bus));
	}
	control = bus->timing->control;
	if (wrrd) {
		control |= I2C_CONTROL_DIR_CHANGE | I2C_CONTROL_RS;
	}
	if (dma) {
		control |= I2C_CONTROL_DMA_EN | I2C_CONTROL_DMAACK_EN | I2C_CONTROL_ASYNC_MODE;
	}

	wr16(bus->regs, I2C_SLAVE_ADDR, ((uint32_t)addr << 1) | (wlen == 0 ? 1u : 0u));
	wr16(bus->regs, I2C_INTR_STAT, I2C_INTR_ALL);
	wr16(bus->regs, I2C_FIFO_ADDR_CLR, I2C_FIFO_CLEAR);
	wr16(bus->regs, I2C_CONTROL, control);
	/* A plain read puts its length in TRANSFER_LEN; a WrRd keeps the read in the AUX one. */
	wr16(bus->regs, I2C_TRANSFER_LEN, wlen != 0 ? wlen : rlen);
	wr16(bus->regs, I2C_TRANSAC_LEN, wrrd ? 2 : 1);
	if (wrrd) {
		wr16(bus->regs, I2C_TRANSFER_LEN_AUX, rlen);
	}

	if (dma) {
		/* i2c-mtk.c, WrRd: CON = 0, both TX and RX addresses set, TX_LEN wlen, RX_LEN rlen. */
		if (wlen != 0) {
			memcpy((void *)dma_buf, write, wlen);
		}
		flush_dcache64(dma_pa, wlen > rlen ? wlen : rlen, TRUE);
		wr(bus->dma, DMA_INT_FLAG, 0);
		wr(bus->dma, DMA_CON, wlen == 0 ? 1u : 0u);
		wr(bus->dma, DMA_TX_MEM_ADDR, (uint32_t)dma_pa);
		wr(bus->dma, DMA_RX_MEM_ADDR, (uint32_t)dma_pa);
		wr(bus->dma, DMA_TX_MEM_ADDR2, (uint32_t)(dma_pa >> 32));
		wr(bus->dma, DMA_RX_MEM_ADDR2, (uint32_t)(dma_pa >> 32));
		wr(bus->dma, DMA_TX_LEN, wlen);
		wr(bus->dma, DMA_RX_LEN, rlen);
		io_sync();
		wr(bus->dma, DMA_EN, 1);
		if (!dma_setup_shown) {
			dma_setup_shown = true;
			printf("mtk6785touch: dma setup: ctl %#x en %#x con %#x int %#x txlen %#x rxlen %#x\n",
			    rd16(bus->regs, I2C_CONTROL), rd(bus->dma, DMA_EN),
			    rd(bus->dma, DMA_CON), rd(bus->dma, DMA_INT_FLAG),
			    rd(bus->dma, DMA_TX_LEN), rd(bus->dma, DMA_RX_LEN));
		}
	} else {
		for (uint32_t i = 0; i < wlen; i++) {
			*(volatile uint8_t *)(bus->regs + I2C_DATA) = write[i];
		}
	}
	wr16(bus->regs, I2C_MCU_INTR, I2C_MCU_INTR_EN);
	io_sync();
	wr16(bus->regs, I2C_START, I2C_TRANSAC_START);

	enum mtk6785_i2c_result result = mtk6785_i2c_wait(&poll, &status);
	if (result != MTK6785_I2C_DONE) {
		return i2c_failed(bus, addr, result == MTK6785_I2C_EXPIRED ? "timed out" : "error", status);
	}
	wr16(bus->regs, I2C_INTR_STAT, status);

	if (rlen != 0) {
		if (dma) {
			/* the lines are clean from the flush above: this only drops them */
			flush_dcache64(dma_pa, rlen, TRUE);
			memcpy(read, (void *)dma_buf, rlen);
		} else {
			for (uint32_t i = 0; i < rlen; i++) {
				read[i] = *(volatile uint8_t *)(bus->regs + I2C_DATA);
			}
		}
	}
	return true;
}

/* ---- the pins (pinctrl-mt6785.c, pinctrl-mtk-common-v2.c) ---- */

#define GPIO_DIR(pin)       (0x000 + ((pin) / 32) * 0x10)
#define GPIO_DIN(pin)       (0x200 + ((pin) / 32) * 0x10)
#define GPIO_MODE_MWR(pin)  (0x300 + ((pin) / 8) * 0x10 + 0x0c)

#define PIN_IRQ             1
#define PIN_RESET           2
#define PIN_SCL0            51
#define PIN_SDA0            52
#define PIN_SCL5            28
#define PIN_SDA5            29
#define PIN_FUNC_I2C        1

static void
pin_mode(unsigned pin, unsigned function)
{
	/* bit 3 of the four-bit field is the MWR's write enable */
	mmio_write((void *)gpio, GPIO_MODE_MWR(pin), (0x8u | function) << ((pin % 8) * 4));
}

static bool
pin_level(unsigned pin)
{
	return ((rd(gpio, GPIO_DIN(pin)) >> (pin % 32)) & 1u) != 0;
}

/* GPIO1's pull-up: pins 0..9 keep their bias in iocfg_lt's single PU/PD bits (no R1R0). */
static void
pin_pull_up(unsigned pin)
{
	uint32_t at = 0x080 + (pin / 32) * 0x10;        /* pins 0..9: the group's first register */
	uint32_t bit = 1u << (3 + (pin % 32));          /* the range's first bit is 3 */

	wr(iocfg_lt, at + 0x4, bit);                    /* PU set */
	wr(iocfg_lt, 0x060 + (pin / 32) * 0x10 + 0x8, bit);     /* PD clear */
	io_sync();
}

/* ---- the clocks (clk-mt6785.c, clk-gate.c, clk-mux.c) ---- */

static bool
clocks_on(void)
{
	const struct mtk6785_touch_mmio top = { (void *)topckgen, mmio_read, mmio_write };
	const struct mtk6785_touch_mmio infra = { (void *)infracfg, mmio_read, mmio_write };
	struct mtk6785_touch_clocks state;
	bool ok = mtk6785_touch_clocks_on(&top, &infra, &state);

	printf("mtk6785touch: clocks %s: AXI %#x -> %#x, I2C %#x, gate status %#x/%#x/%#x\n",
	    ok ? "ready" : "unavailable", state.axi_before, state.axi_after, state.i2c_after,
	    state.cg[0], state.cg[1], state.cg[2]);
	return ok;
}

/* ---- the MT6360's LDO bank at 0x64 on i2c5 (mt6360_ldo_i2c.c) ---- */

#define LDO2_VSEL           0x15
#define LDO2_ENABLE         0x11
#define LDO2_ENABLE_BIT     (1u << 6)
#define LDO2_2800MV         0x8a

static bool
ldo_read(uint8_t reg, uint8_t *value)
{
	uint8_t answer[MT6360_LDO_READ_LEN];

	if (!i2c_xfer(&i2c5, MT6360_LDO_ADDR, &reg, 1, answer, sizeof(answer))) {
		return false;
	}
	if (!mtk6785_ldo_read_value(reg, answer, value)) {
		printf("mtk6785touch: the ldo's register %#x: bad crc\n", reg);
		return false;
	}
	return true;
}

static bool
ldo_update(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t old, msg[MT6360_LDO_WRITE_LEN], check;

	if (!ldo_read(reg, &old)) {
		return false;
	}
	uint8_t updated = (uint8_t)((old & ~mask) | (value & mask));
	return updated == old || (mtk6785_ldo_write_msg(reg, updated, msg) &&
	       i2c_xfer(&i2c5, MT6360_LDO_ADDR, msg, sizeof(msg), NULL, 0) &&
	       ldo_read(reg, &check) && (check & mask) == (updated & mask));
}

/*
 * MT6360 PMU at 0x34 is not the LDO bank. rosemary/cust.dtsi subpmic@34;
 * mt6360_pmu_i2c.c's device check and mt6360_pmu{,_chg}.h's status fields. Only
 * the register pointer is written (SMBus read byte data); no charger policy writes.
 * The touch worker is the sole owner of I2C5, including both this and the LDO RMWs.
 */
#define PMU_ADDR        0x34
#define PMU_DEV_INFO    0x00
#define PMU_CHG_CTRL2   0x12
#define PMU_CHG_STAT    0x4a
#define PMU_CHG_STAT1   0xe0

static bool
pmu_read(uint8_t reg, uint8_t *value)
{
	return i2c_xfer(&i2c5, PMU_ADDR, &reg, 1, value, 1);
}

/* What the charger last said, for the battery's power source (no I2C outside the touch worker). */
static int charger_external, charger_status;

void
hakios_mtk6785_charger_state(int *external, int *status)
{
	*external = charger_external;
	*status = charger_status;
}

static void
charger_probe(void)
{
	static const char *const states[] = { "ready", "progress", "done", "fault" };
	uint8_t id, ctrl2, stat, stat1;

	if (!pmu_read(PMU_DEV_INFO, &id)) {
		printf("mt6360charger: status unknown (PMU did not answer)\n");
		return;
	}
	if ((id & 0xf0) != 0x50) {
		printf("mt6360charger: status unknown (unexpected DEV_INFO %#x)\n", id);
		return;
	}
	if (!pmu_read(PMU_CHG_CTRL2, &ctrl2) || !pmu_read(PMU_CHG_STAT, &stat) ||
	    !pmu_read(PMU_CHG_STAT1, &stat1)) {
		printf("mt6360charger: status unknown (incomplete read)\n");
		return;
	}
	printf("mt6360charger: rev %u, CHG_EN %u, CHG_STAT %s, PWR_RDY %u (raw %#x/%#x/%#x)\n",
	    id & 0x0fu, ctrl2 & 1u, states[stat >> 6], stat1 >> 7, ctrl2, stat, stat1);
	/* POWER_SUPPLY_STATUS_*: 1 charging, 2 discharging, 3 not charging, 4 full */
	charger_external = stat1 >> 7;
	charger_status = charger_external ? (stat >> 6 == 1 ? 1 : stat >> 6 == 2 ? 4 : 3) : 2;
}

/* ---- the chip (fts_core.c) ---- */

#define FTS_ADDR            0x38
#define FTS_REG_REPORT      0x00        /* focaltech_core.c fts_read_touchdata(): buf[0] = 0x00 */
#define FTS_REG_CHIP_ID     0xa3
#define FTS_REG_CHIP_ID2    0x9f
#define FTS_REG_POWER_MODE  0xa5        /* focaltech_common.h FTS_REG_POWER_MODE */
#define FTS_REG_GESTURE_EN  0xd0        /* focaltech_common.h FTS_REG_GESTURE_EN */
#define FTS_POWER_MODE_ACTIVE 0x00      /* 0x03 is the vendor's sleep value */
#define FTS_CHIP_ID         0x5452

static bool
fts_read_reg(uint8_t reg, uint8_t *value)
{
	return i2c_xfer(&i2c0, FTS_ADDR, &reg, 1, value, 1);
}

static bool
fts_write_reg(uint8_t reg, uint8_t value)
{
	uint8_t command[2] = { reg, value };

	return i2c_xfer(&i2c0, FTS_ADDR, command, 2, NULL, 0);
}

static bool
fts_report(uint8_t *report)
{
	uint8_t command = FTS_REG_REPORT;

	/*
	 * focaltech_i2c.c's standard path passes a write message (the register, 0x00) and a read
	 * message to i2c_transfer; i2c-mtk.c's mt_i2c_should_combine() turns that pair into a
	 * WrRd. One transaction, 1 byte out and 63 bytes in through the AP-DMA.
	 */
	return i2c_xfer(&i2c0, FTS_ADDR, &command, 1, report, MTK6785_FTS_REPORT_LEN);
}

/* ---- power, reset, and the thread that watches the line ---- */

static bool
touch_power_on(const struct mtk6785_touch_mmio *pins)
{
	uint8_t high = 0, low = 0;

	/* Load the reset latch before selecting GPIO output; never drive the IRQ line. */
	mtk6785_touch_gpio_output(pins, PIN_RESET, false);
	pin_mode(PIN_RESET, 0);
	uint32_t dir = rd(gpio, GPIO_DIR(PIN_RESET)); /* IRQ and reset share DIR bank 0 */
	if ((dir & ((1u << PIN_IRQ) | (1u << PIN_RESET))) != (1u << PIN_RESET)) {
		printf("mtk6785touch: unexpected GPIO direction %#x\n", dir);
		return false;
	}
	/* fts_power_source_ctrl(): RESET low for 20 ms before enable, high 20 ms after. */
	delay(20000);
	if (!ldo_update(LDO2_VSEL, 0xff, LDO2_2800MV) ||
	    !ldo_update(LDO2_ENABLE, LDO2_ENABLE_BIT, LDO2_ENABLE_BIT)) {
		printf("mtk6785touch: unable to verify VTP LDO2; keeping RESET low\n");
		return false;
	}
	delay(20000);
	mtk6785_touch_gpio_output(pins, PIN_RESET, true);
	delay(200000);  /* focaltech_core.c fts_reset_proc(200) settle time before probing ID */

	for (unsigned i = 0; i < 20; i++) {
		if (fts_read_reg(FTS_REG_CHIP_ID, &high) &&
		    fts_read_reg(FTS_REG_CHIP_ID2, &low) &&
		    (((uint32_t)high << 8) | low) == FTS_CHIP_ID) {
			/*
			 * The chip keeps whatever power mode it had when Android
			 * suspended (fts_write_reg(FTS_REG_POWER_MODE, 0x03) in
			 * tpd_suspend). VTP LDO2 is never cycled here, so the
			 * hardware reset alone left it asleep: run v4/v5 showed
			 * no IRQ for 78-108 s, then normal touch once something
			 * woke it. Explicitly select ACTIVE and turn the gesture
			 * engine off, and log what the chip reported first.
			 */
			uint8_t mode = 0xff, gesture = 0xff, after = 0xff;
			bool have_mode = fts_read_reg(FTS_REG_POWER_MODE, &mode);
			bool have_gesture = fts_read_reg(FTS_REG_GESTURE_EN, &gesture);
			bool woke = fts_write_reg(FTS_REG_POWER_MODE, FTS_POWER_MODE_ACTIVE) &&
			    fts_write_reg(FTS_REG_GESTURE_EN, 0) &&
			    fts_read_reg(FTS_REG_POWER_MODE, &after);

			printf("mtk6785touch: wake: power mode %#x gesture %#x -> %#x (%s)\n",
			    have_mode ? mode : 0xff, have_gesture ? gesture : 0xff,
			    after, woke ? "active" : "no answer");
			delay(10000);
			return true;
		}
		if (!i2c0.ready) {
			return false;
		}
		delay(10000);
	}
	printf("mtk6785touch: the chip does not answer (id %#x %#x)\n", high, low);
	return false;
}

#define FTS_DRAIN_LIMIT         4
#define FTS_DIAG_SECONDS        5
#define FTS_DIAG_SUMMARIES      30
#define FTS_DIAG_EDGE_LINES     64
#define FTS_DIAG_REJECT_LINES   8   /* per count-related reason */

struct fts_diag {
	unsigned polls, low, capped, reads, errors, malformed, posts, downs, ups;
	unsigned rejected[1 - MTK6785_FTS_COUNT_MISMATCH];
	unsigned summaries, edge_lines;
	uint64_t max_gap, max_read;
};

static uint64_t
diag_us(uint64_t ticks)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / NSEC_PER_USEC;
}

/* Bounded touch_lat=1 details: the console is cropped, but the watcher also saves host_keep. */
static void fts_diag_line(const char *format, ...) __printflike(1, 2);

static void
fts_diag_line(const char *format, ...)
{
	char line[224];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line) - 1, format, ap);
	va_end(ap);
	size_t length = strlen(line);
	line[length++] = '\n';
	line[length] = 0;
	loader_log_line(line);
#ifdef HAKIOS_MTK6785_MALI
	hakios_mtk6785_host_keep_append(line, length);
#endif
}

static void
fts_diag_summary(struct fts_diag *stats)
{
	uint64_t at = diag_us(mach_absolute_time());

	fts_diag_line("mtk6785touch: stats at_us=%llu polls=%u low=%u capped=%u reads=%u errors=%u posts=%u down=%u up=%u",
	    at, stats->polls, stats->low, stats->capped, stats->reads, stats->errors, stats->posts, stats->downs, stats->ups);
	fts_diag_line("mtk6785touch: rejects at_us=%llu bad_len=%u bad_count=%u bad_record=%u empty=%u zero_live=%u mismatch=%u max_gap_us=%llu max_xfer_us=%llu",
	    at, stats->rejected[-MTK6785_FTS_BAD_LENGTH], stats->rejected[-MTK6785_FTS_BAD_COUNT],
	    stats->rejected[-MTK6785_FTS_BAD_RECORD], stats->rejected[-MTK6785_FTS_NO_RECORDS],
	    stats->rejected[-MTK6785_FTS_ACTIVE_AT_ZERO], stats->rejected[-MTK6785_FTS_COUNT_MISMATCH],
	    diag_us(stats->max_gap), diag_us(stats->max_read));
	stats->max_gap = stats->max_read = 0;
}

static void
fts_diag_frame(struct fts_diag *stats, int posted, const struct mtk6785_fts_frame_info *info,
    uint64_t read_at, uint64_t elapsed)
{
	if (posted < 0) {
		unsigned rejected = ++stats->rejected[-posted];
		if ((posted == MTK6785_FTS_COUNT_MISMATCH || posted == MTK6785_FTS_ACTIVE_AT_ZERO) &&
		    rejected <= FTS_DIAG_REJECT_LINES) {
			fts_diag_line("mtk6785touch: count reject at_us=%llu read=%u header=%u active=%u result=%d",
			    diag_us(read_at), stats->reads, info->points, info->active, posted);
		}
		return;
	}
	stats->downs += __builtin_popcount(info->down);
	stats->ups += __builtin_popcount(info->up);
	if ((info->down || info->up) && stats->edge_lines < FTS_DIAG_EDGE_LINES) {
		stats->edge_lines++;
		fts_diag_line("mtk6785touch: edge at_us=%llu read=%u xfer_us=%llu down_mask=%#x up_mask=%#x",
		    diag_us(read_at), stats->reads, diag_us(elapsed), info->down, info->up);
	}
}

static void
touch_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t frame[MTK6785_FTS_REPORT_LEN];
	uint32_t poll_us = 8000, charger = 0, latency = 0;
	struct fts_diag stats = { 0 };
	uint64_t previous_poll = 0, diag_interval = 0, next_diag = 0;
	static char poll_event;

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	PE_parse_boot_argn("touch_lat", &latency, sizeof(latency));
	if (poll_us < 1000 || poll_us > 100000) {
		poll_us = 8000;
	}
	gpio = ml_io_map(GPIO_PHYS, 0x1000);
	iocfg_lt = ml_io_map(IOCFG_LT_PHYS, 0x1000);
	topckgen = ml_io_map(TOPCKGEN_PHYS, 0x1000);
	infracfg = ml_io_map(INFRACFG_PHYS, 0x1000);
	i2c0.regs = ml_io_map(I2C0_PHYS, 0x1000);
	i2c0.dma = ml_io_map(I2C0_DMA_PHYS, 0x80);
	i2c5.regs = ml_io_map(I2C5_PHYS, 0x1000);
	i2c5.dma = ml_io_map(I2C5_DMA_PHYS, 0x80);
	if (gpio == 0 || iocfg_lt == 0 || topckgen == 0 || infracfg == 0 ||
	    i2c0.regs == 0 || i2c0.dma == 0 || i2c5.regs == 0 || i2c5.dma == 0) {
		printf("mtk6785touch: cannot map the registers\n");
		return;
	}
	if (!clocks_on()) {
		return;
	}
	if (kmem_alloc_contig(kernel_map, &dma_buf, DMA_BUF_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("mtk6785touch: no contiguous DMA memory\n");
		return;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)dma_buf);

	if (!pn) {
		printf("mtk6785touch: the DMA memory has no physical page\n");
		return;
	}
	dma_pa = ptoa_64(pn);
	clock_interval_to_absolutetime_interval(I2C_XFER_TIMEOUT_US, NSEC_PER_USEC, &i2c_xfer_timeout);

	pin_mode(PIN_SCL0, PIN_FUNC_I2C);
	pin_mode(PIN_SDA0, PIN_FUNC_I2C);
	pin_mode(PIN_SCL5, PIN_FUNC_I2C);
	pin_mode(PIN_SDA5, PIN_FUNC_I2C);
	i2c0.timing = mtk6785_touch_i2c_timing(false);
	i2c5.timing = mtk6785_touch_i2c_timing(true);
	if (!i2c_init(&i2c0) || !i2c_init(&i2c5)) {
		return;
	}
	printf("mtk6785touch: i2c0 fast/open-drain, i2c5 HS/push-pull (HS %#x)\n",
	    rd16(i2c5.regs, I2C_HS));
	if (PE_parse_boot_argn("mtk_charger_probe", &charger, sizeof(charger)) && charger == 1) {
		charger_probe();
	}
	if (!i2c5.ready) {
		return;
	}
	const struct mtk6785_touch_mmio pins = { (void *)gpio, mmio_read, mmio_write };
	mtk6785_touch_gpio_input(&pins, PIN_IRQ);
	pin_mode(PIN_IRQ, 0);
	pin_pull_up(PIN_IRQ);
	if (!touch_power_on(&pins)) {
		return;
	}
	printf("mtk6785touch: the FT5452 is up; its line is %s, looked at every %u us\n",
	    pin_level(PIN_IRQ) ? "idle" : "asserted", poll_us);
	bool trace = latency == 1;
	if (trace) {
		uint32_t epoch = 0;

		PE_parse_boot_argn("epoch", &epoch, sizeof(epoch));
		clock_interval_to_absolutetime_interval(FTS_DIAG_SECONDS, NSEC_PER_SEC, &diag_interval);
		next_diag = mach_absolute_time() + diag_interval;
		fts_diag_line("mtk6785touch: diag epoch=%u poll_us=%u strict parser, GPIO level sampling", epoch, poll_us);
	}

	for (;;) {
		uint64_t poll_at = trace ? mach_absolute_time() : 0;
		unsigned n;

		if (trace && previous_poll && poll_at - previous_poll > stats.max_gap) {
			stats.max_gap = poll_at - previous_poll;
		}
		previous_poll = poll_at;
		stats.polls++;
		/* Never monopolize the worker if the interrupt line stays asserted. */
		for (n = 0; n < FTS_DRAIN_LIMIT && !pin_level(PIN_IRQ); n++) {
			stats.low += n == 0;
			stats.reads++;
			uint64_t start = trace ? mach_absolute_time() : 0;
			bool ok = fts_report(frame);
			uint64_t read_at = trace ? mach_absolute_time() : 0;
			uint64_t elapsed = read_at - start;
			if (elapsed > stats.max_read) {
				stats.max_read = elapsed;
			}
			if (!ok) {
				stats.errors++;
				if (!i2c0.ready) {
					unsigned released = hakios_mtk6785_touch_release_all();
					if (trace) {
						stats.posts += released;
						stats.ups += released;
						fts_diag_line("mtk6785touch: transport stopped, forced_up=%u", released);
						fts_diag_summary(&stats);
					}
					return;
				}
				break;
			}
			struct mtk6785_fts_frame_info info;
			int posted = hakios_mtk6785_touch_frame(frame, sizeof(frame), trace ? &info : NULL);
			if (stats.reads - stats.errors <= 8) {
				printf("mtk6785touch: report %02x %02x %02x %02x %02x %02x %02x %02x -> %d\n",
				    frame[0], frame[1], frame[2], frame[3], frame[4], frame[5], frame[6], frame[7], posted);
			}
			if (posted < 0) {
				stats.malformed++;
			} else {
				stats.posts += posted;
			}
			if (trace) {
				fts_diag_frame(&stats, posted, &info, read_at, elapsed);
			}
		}
		stats.capped += n == FTS_DRAIN_LIMIT;
		if (trace && poll_at >= next_diag && stats.summaries < FTS_DIAG_SUMMARIES) {
			fts_diag_summary(&stats);
			stats.summaries++;
			next_diag = poll_at + diag_interval;
		} else if (!trace && stats.polls % (60 * (1000000 / poll_us)) == 0) {
			printf("mtk6785touch: %u reports, %u malformed, %u I2C failures, %u events; the line is %s\n",
			    stats.reads - stats.errors, stats.malformed, i2c0.failures, stats.posts,
			    pin_level(PIN_IRQ) ? "idle" : "asserted");
		}
		uint64_t deadline;
		clock_interval_to_deadline(poll_us, NSEC_PER_USEC, &deadline);
		assert_wait_deadline((event_t)&poll_event, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

void
hakios_tcm_init(void)
{
	uint32_t which = 0;
	thread_t thread;

	/* 2 is this phone's FocalTech; 1 is the MT6768's TCM chip, which has a driver of its own. */
	if (!PE_parse_boot_argn("touchscreen", &which, sizeof(which)) || which != 2) {
		return;
	}
	if (kernel_thread_start(touch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("mtk6785touch: cannot start the thread that reads the touch screen\n");
	}
}
