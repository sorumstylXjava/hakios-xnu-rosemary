/*
 * The touch screen of the Redmi Note 10S (`rosemary`): a FocalTech FT5452 on I2C0 at 0x38,
 * as a source of touches for /dev/hakios-touch (sys/hakios.input.h). Only with boot-arg
 * touchscreen=2: every address below belongs to this phone.
 *
 * Android's device tree says where it is (mediatek/mt6785.dts, rosemary's cust.dtsi and
 * touchscreen.dtsi):
 *   touch@0               focaltech,fts at 0x38 on i2c0 (0x11007000, DMA 0x11000080), clock-div 5
 *   focaltech,irq-gpio    GPIO1, low while a report waits (the vendor driver asks for a falling edge)
 *   focaltech,reset-gpio  GPIO2, low to hold the chip in reset
 *   vtouch-supply         MT6360 LDO2 ("VTP", 2.8 V) on i2c5 (0x11016000) at 0x64 -- the LDO
 *                         bank's own address, not the PMIC's 0x34; its registers carry a CRC8
 *   focaltech,display-coords 0 0 1079 2399, focaltech,max-touch-number 10
 *
 * The chip keeps its firmware in its own flash: unlike the MT6768's TD4160 there is nothing for
 * the loader to load. After a reset it reports on its own, one 62-byte record per interrupt.
 *
 * There is no clock, pin or i2c framework in this kernel, so the driver reaches the registers
 * itself:
 *   clocks  i2c_sel in topckgen from clk26m (the mux's parent 0); its gate bit 7 is active low,
 *           so the clock is let through by writing the bit to the CLR register. The three infra
 *           gates: I2C0 bit 11 in infra0, AP_DMA bit 18 in infra1, I2C5 bit 18 in infra2. Each is
 *           enabled by writing its bit to the SET register (clk-gate.c: mtk_cg_enable).
 *   pins    GPIO51/52 and 28/29 at function 1 (SCL0/SDA0, SCL5/SDA5), GPIO1 input with a pull-up,
 *           GPIO2 output. On the MT6785 the mode register is written through the "race free"
 *           MWR register at +0xc of each eight-pin group, with bit 3 set as the write enable
 *           (pinctrl-mtk-common-v2.c: mtk_hw_set_mode_race_free, race_free_access = true).
 *   i2c     the controller in FIFO mode for eight bytes or fewer, and its AP-DMA for the report
 *           read; no interrupts, the status register is polled. "ver 2" register offsets.
 *   chip    a report is register 0x01 read as 62 bytes; the chip id is 0x54 0x52 in 0xA3/0x9F
 *
 * Register layouts: the MTK 4.14 i2c driver (drivers/i2c/busses/i2c-mtk.c, i2c-mtk.h -- ver 2
 * offsets), the MT6360 LDO bank's protocol (drivers/misc/mediatek/pmic/mt6360/mt6360_ldo_i2c.c,
 * crc8_populate_msb(table, 0x7)), the chip's report (drivers/input/touchscreen/mediatek/
 * fts_core.c), and the pins (drivers/pinctrl/mediatek/pinctrl-mt6785.c). AGENTS.md §7.4 has the
 * table with the sources.
 *
 * The picture is the iPhone X's 375 x 812 points at two pixels a point, 750 x 1624, centred on
 * the 1080 x 2400 panel (MiniIOMobileFramebuffer.cpp, fbfit=3), so a finger is placed inside that
 * band: outside it counts as its edge.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern ppnum_t pmap_find_phys(pmap_t map, addr64_t va);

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

/*
 * The i2c controller's registers are 16 bits wide (i2c-mtk.c writes them with writew and
 * reads them with readw); only the AP-DMA beside it takes 32-bit accesses. A 32-bit write to
 * CONTROL loses DMAACK_EN and ASYNC_MODE -- measured: a written 0x33e reads back 0x3e, and a
 * DMA transfer then never completes.
 */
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

#define I2C_CONTROL_RS          (1u << 1)
#define I2C_CONTROL_DMA_EN      (1u << 2)
#define I2C_CONTROL_CLK_EXT_EN  (1u << 3)
#define I2C_CONTROL_DIR_CHANGE  (1u << 4)
#define I2C_CONTROL_ACKERR_DET_EN (1u << 5)
#define I2C_CONTROL_DMAACK_EN   (1u << 8)
#define I2C_CONTROL_ASYNC_MODE  (1u << 9)

#define I2C_TRANSAC_COMP    (1u << 0)
#define I2C_ACKERR          (1u << 1)
#define I2C_HS_NACKERR      (1u << 2)
#define I2C_ARB_LOST        (1u << 3)
#define I2C_TIMEOUT         (1u << 5)
#define I2C_BUS_ERR         (1u << 8)
#define I2C_INTR_ALL        (I2C_TRANSAC_COMP | I2C_ACKERR | I2C_HS_NACKERR | \
			    I2C_ARB_LOST | I2C_TIMEOUT | I2C_BUS_ERR | (1u << 4) | \
			    (1u << 6) | (1u << 7))
#define I2C_INTR_ERRORS     (I2C_ACKERR | I2C_HS_NACKERR | I2C_ARB_LOST | I2C_TIMEOUT | I2C_BUS_ERR)

/* the AP-DMA beside the controller (i2c-mtk.h, DMA_REGS_OFFSET) */
#define DMA_INT_FLAG        0x00
#define DMA_EN              0x08
#define DMA_RST             0x0c
#define DMA_CON             0x18
#define DMA_TX_MEM_ADDR     0x1c
#define DMA_RX_MEM_ADDR     0x20
#define DMA_TX_LEN          0x24
#define DMA_RX_LEN          0x28
#define DMA_TX_MEM_ADDR2    0x54
#define DMA_RX_MEM_ADDR2    0x58

/*
 * The bus's timing, from i2c-mtk.c's mtk_i2c_calculate_speed() for the 5.2 MHz the mux gives
 * (26 MHz / clock-div 5) and 400 kHz: TIMING 0x0006 with I2C_TIMEOUT_EN set, LTIMING 0x0008,
 * HW_TIMEOUT 0x484 (2 ms of SCL low), CLOCK_DIV 0x0404 (divider 5 in both halves). The start
 * condition and delay are the ones the driver writes for any speed at or below 400 kHz:
 * EXT_CONF 0x1801 (the SoC's ext_time_config) and DELAY_LEN 0x0a.
 */
#define I2C_TIMING_400K     0x0007
#define I2C_LTIMING_400K    0x0008
#define I2C_HW_TIMEOUT_400K 0x0484
#define I2C_CLOCK_DIV_5     0x0404
#define I2C_EXT_CONF_6785   0x1801
#define I2C_DELAY_LEN_5SCL  0x000a

/* ---- the clocks (clk-mt6785.c, clk-gate.c, clk-mux.c) ---- */

#define TOP_CK_CFG_0        0x020
#define TOP_CK_CFG_0_SET    0x024
#define TOP_CK_CFG_0_CLR    0x028
#define TOP_CK_CFG_9        0x0b0
#define TOP_CK_CFG_9_SET    0x0b4
#define TOP_CK_CFG_9_CLR    0x0b8
#define TOP_CK_CFG_UPDATE   0x008
#define AXI_SEL_FIELD       0x3u
#define AXI_SEL_GATE        (1u << 7)   /* 1 = gated off; enable writes it to CLR */
#define AXI_SEL_UPDATE      (1u << 0)
#define I2C_SEL_FIELD       0x3u
#define I2C_SEL_GATE        (1u << 7)   /* 1 = gated off; enable writes it to CLR */
#define I2C_SEL_UPDATE      (1u << 5)

/*
 * clk-gate.c: mtk_clk_gate_ops_setclr's enable is mtk_cg_clr_bit(), which writes the bit to
 * the CLR register; is_enabled is mtk_cg_bit_is_cleared(), so a STA bit of 0 means the clock
 * is on. Writing the SET register gates the clock off -- measured: INFRA1_STA stayed 0x40000
 * (bit 18 set) and the AP-DMA ignored every write.
 */
#define INFRA0_CG_CLR       0x084
#define INFRA1_CG_CLR       0x08c
#define INFRA2_CG_CLR       0x0a8
#define INFRA0_CG_STA       0x090
#define INFRA1_CG_STA       0x094
#define INFRA2_CG_STA       0x0ac
#define INFRA_I2C0_CG       (1u << 11)
#define INFRA_AP_DMA_CG     (1u << 18)
#define INFRA_I2C5_CG       (1u << 18)

struct mtk_i2c {
	vm_offset_t regs, dma;
	bool push_pull;
};

static struct mtk_i2c i2c0 = { 0, 0, false };   /* the touch screen: open drain (cust.dtsi) */
static struct mtk_i2c i2c5 = { 0, 0, true };    /* the MT6360's LDO bank: push-pull (cust.dtsi) */

static void
i2c_init(struct mtk_i2c *bus)
{
	wr16(bus->regs, I2C_INTR_MASK, 0);
	wr16(bus->regs, I2C_INTR_STAT, I2C_INTR_ALL);
	wr16(bus->regs, I2C_SOFTRESET, 1);
	wr16(bus->regs, I2C_IO_CONFIG, bus->push_pull ? 0x0 : 0x3);
	wr16(bus->regs, I2C_TIMING, I2C_TIMING_400K);
	wr16(bus->regs, I2C_LTIMING, I2C_LTIMING_400K);
	wr16(bus->regs, I2C_HS, 0);
	wr16(bus->regs, I2C_CLOCK_DIV, I2C_CLOCK_DIV_5);
	wr16(bus->regs, I2C_HW_TIMEOUT, I2C_HW_TIMEOUT_400K);
	wr16(bus->regs, I2C_EXT_CONF, I2C_EXT_CONF_6785);
	wr16(bus->regs, I2C_DELAY_LEN, I2C_DELAY_LEN_5SCL);
	wr(bus->dma, DMA_RST, 1);               /* warm reset; EN must fall back to 0 */
	delay(5);
	wr(bus->dma, DMA_RST, 0);               /* release it: the bit is a level on this block */
	delay(1);
	if (rd(bus->dma, DMA_EN) != 0) {
		printf("mtk6785touch: the i2c dma at %#lx does not reset\n", (unsigned long)bus->dma);
	}
	__asm__ volatile("dsb sy");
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
	uint32_t control = I2C_CONTROL_ACKERR_DET_EN | I2C_CONTROL_CLK_EXT_EN;
	uint32_t status = 0;
	static bool dma_setup_shown = false;

	if (wrrd) {
		control |= I2C_CONTROL_DIR_CHANGE | I2C_CONTROL_RS;
	}
	if (dma) {
		control |= I2C_CONTROL_DMA_EN | I2C_CONTROL_DMAACK_EN | I2C_CONTROL_ASYNC_MODE;
	}

	wr16(bus->regs, I2C_SLAVE_ADDR, ((uint32_t)addr << 1) | (wlen == 0 ? 1u : 0u));
	wr16(bus->regs, I2C_INTR_STAT, I2C_INTR_ALL);
	wr16(bus->regs, I2C_FIFO_ADDR_CLR, 1);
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
	wr16(bus->regs, I2C_MCU_INTR, 1);
	__asm__ volatile("dsb sy");
	wr16(bus->regs, I2C_START, 1);

	for (uint32_t spin = 0; spin < 1000000; spin++) {
		status = rd16(bus->regs, I2C_INTR_STAT);
		if ((status & I2C_INTR_ERRORS) != 0 || (status & I2C_TRANSAC_COMP) != 0) {
			break;
		}
	}
	if ((status & I2C_TRANSAC_COMP) == 0) {
		printf("mtk6785touch: i2c %#x %s: status %#x (dma en %#x con %#x int %#x rst %#x ctl %#x axi %#x g1 %#x pa %#llx)\n",
		    addr, (status & I2C_INTR_ERRORS) != 0 ? "error" : "timed out", status,
		    rd(bus->dma, DMA_EN), rd(bus->dma, DMA_CON), rd(bus->dma, DMA_INT_FLAG),
		    rd(bus->dma, DMA_RST), rd16(bus->regs, I2C_CONTROL),
		    rd(topckgen, TOP_CK_CFG_0), rd(infracfg, INFRA1_CG_STA),
		    (unsigned long long)dma_pa);
		wr16(bus->regs, I2C_INTR_STAT, I2C_INTR_ALL);
		i2c_init(bus);
		return false;
	}
	wr16(bus->regs, I2C_INTR_STAT, I2C_INTR_ALL);

	if (read != NULL && rlen != 0) {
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

#define GPIO_DIR_SET(pin)   (0x004 + ((pin) / 32) * 0x10)
#define GPIO_DIR_CLR(pin)   (0x008 + ((pin) / 32) * 0x10)
#define GPIO_DOUT_SET(pin)  (0x104 + ((pin) / 32) * 0x10)
#define GPIO_DOUT_CLR(pin)  (0x108 + ((pin) / 32) * 0x10)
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
	wr(gpio, GPIO_MODE_MWR(pin), (0x8u | function) << ((pin % 8) * 4));
	__asm__ volatile("dsb sy");
}

static void
pin_output(unsigned pin, bool high)
{
	wr(gpio, GPIO_DIR_CLR(pin), 1u << (pin % 32));          /* 0 = output */
	wr(gpio, high ? GPIO_DOUT_SET(pin) : GPIO_DOUT_CLR(pin), 1u << (pin % 32));
	__asm__ volatile("dsb sy");
}

static void
pin_input(unsigned pin)
{
	wr(gpio, GPIO_DIR_SET(pin), 1u << (pin % 32));          /* 1 = input */
	__asm__ volatile("dsb sy");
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
	__asm__ volatile("dsb sy");
}

/* ---- the clocks (clk-mt6785.c, clk-gate.c, clk-mux.c) ---- */

static void
clocks_on(void)
{
	uint32_t cfg = rd(topckgen, TOP_CK_CFG_9);
	uint32_t axi = rd(topckgen, TOP_CK_CFG_0);

	wr(topckgen, TOP_CK_CFG_9_CLR, I2C_SEL_GATE);           /* gate bit is active low */
	if ((cfg & I2C_SEL_FIELD) != 0) {
		wr(topckgen, TOP_CK_CFG_9_CLR, I2C_SEL_FIELD);  /* parent 0: clk26m */
		wr(topckgen, TOP_CK_CFG_9_SET, 0);
		wr(topckgen, TOP_CK_CFG_UPDATE, I2C_SEL_UPDATE);
	}
	/*
	 * The AP-DMA gate's parent is the axi_sel mux, not clk26m. The vendor's clock driver
	 * marks that mux CLK_IS_CRITICAL and opens its gate during boot; LK leaves it gated here
	 * and a gated AP-DMA ignores every write -- EN stays 0 and CON reads back 0x8 whatever
	 * we write (measured). Open the gate, give the mux clk26m and commit via its update bit.
	 */
	wr(topckgen, TOP_CK_CFG_0_CLR, AXI_SEL_GATE);
	if ((axi & AXI_SEL_FIELD) != 0) {
		wr(topckgen, TOP_CK_CFG_0_CLR, AXI_SEL_FIELD);  /* parent 0: clk26m */
		wr(topckgen, TOP_CK_CFG_0_SET, 0);
	}
	wr(topckgen, TOP_CK_CFG_UPDATE, AXI_SEL_UPDATE);
	printf("mtk6785touch: clock gates before: infra0 %#x, infra1 %#x, infra2 %#x\n",
	    rd(infracfg, INFRA0_CG_STA), rd(infracfg, INFRA1_CG_STA),
	    rd(infracfg, INFRA2_CG_STA));
	wr(infracfg, INFRA0_CG_CLR, INFRA_I2C0_CG);
	wr(infracfg, INFRA1_CG_CLR, INFRA_AP_DMA_CG);
	wr(infracfg, INFRA2_CG_CLR, INFRA_I2C5_CG);
	__asm__ volatile("dsb sy");
	printf("mtk6785touch: clock gates after: infra0 %#x, infra1 %#x, infra2 %#x\n",
	    rd(infracfg, INFRA0_CG_STA), rd(infracfg, INFRA1_CG_STA),
	    rd(infracfg, INFRA2_CG_STA));
}

/* ---- the MT6360's LDO bank at 0x64 on i2c5 (mt6360_ldo_i2c.c) ---- */

#define LDO_ADDR            0x64
#define LDO2_VSEL           0x15
#define LDO2_ENABLE         0x11
#define LDO2_ENABLE_BIT     (1u << 6)
#define LDO2_2800MV         0x8a

/* crc8_populate_msb(table, 0x7): polynomial 0x07, MSB first, initial value 0. */
static uint8_t
crc8(const uint8_t *data, uint32_t length)
{
	uint8_t crc = 0;

	for (uint32_t i = 0; i < length; i++) {
		crc ^= data[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
		}
	}
	return crc;
}

/*
 * The bank's protocol: the register byte carries the length in bits 7:6, and a CRC8 over the
 * address byte, the register byte and the data follows. A read is that register byte written,
 * then the data and the CRC read back.
 */
static bool
ldo_read(uint8_t reg, uint8_t *value)
{
	uint8_t chunk[3], answer[2];

	chunk[0] = (LDO_ADDR << 1) | 1;         /* the read address, as it is on the wire */
	chunk[1] = reg & 0x3f;                  /* one byte of data */
	if (!i2c_xfer(&i2c5, LDO_ADDR, &chunk[1], 1, answer, 2)) {
		return false;
	}
	chunk[2] = answer[0];
	if (crc8(chunk, sizeof(chunk)) != answer[1]) {
		printf("mtk6785touch: the ldo's register %#x: bad crc\n", reg);
		return false;
	}
	*value = answer[0];
	return true;
}

static bool
ldo_write(uint8_t reg, uint8_t value)
{
	uint8_t chunk[4];

	chunk[0] = LDO_ADDR << 1;               /* the write address, as it is on the wire */
	chunk[1] = reg & 0x3f;
	chunk[2] = value;
	chunk[3] = crc8(chunk, 3);
	return i2c_xfer(&i2c5, LDO_ADDR, &chunk[1], 3, NULL, 0);
}

static bool
ldo_update(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t old = 0;

	if (!ldo_read(reg, &old)) {
		return false;
	}
	old = (uint8_t)((old & ~mask) | (value & mask));
	return ldo_write(reg, old);
}

/* ---- the chip (fts_core.c) ---- */

#define FTS_ADDR            0x38
#define FTS_REG_REPORT      0x00        /* focaltech_core.c fts_read_touchdata(): buf[0] = 0x00 */
#define FTS_REPORT_LEN      63          /* 10 fingers x 6 bytes + 3, data->pnt_buf_size */
#define FTS_REG_CHIP_ID     0xa3
#define FTS_REG_CHIP_ID2    0x9f
#define FTS_CHIP_ID         0x5452

static bool
fts_read_reg(uint8_t reg, uint8_t *value)
{
	return i2c_xfer(&i2c0, FTS_ADDR, &reg, 1, value, 1);
}

static bool
fts_report(uint8_t *report)
{
	uint8_t command = FTS_REG_REPORT;

	report[0] = command;
	/*
	 * focaltech_i2c.c's standard path passes a write message (the register, 0x00) and a read
	 * message to i2c_transfer; i2c-mtk.c's mt_i2c_should_combine() turns that pair into a
	 * WrRd. One transaction, 1 byte out and 63 bytes in through the AP-DMA.
	 */
	return i2c_xfer(&i2c0, FTS_ADDR, &command, 1, report + 1, FTS_REPORT_LEN);
}

/* ---- what a report holds ---- */

#define FTS_MAX_FINGERS     10
#define FTS_ONE_FINGER      6
#define FTS_BASE            4           /* report[0] is the register; focaltech_core.h's FTS_TOUCH_X_H_POS is 3 */

#define FTS_EVENT_DOWN      0
#define FTS_EVENT_UP        1
#define FTS_EVENT_CONTACT   2

#define PANEL_W             1080
#define PANEL_H             2400
#define PICTURE_W           750         /* 375 x 812 points at two pixels a point */
#define PICTURE_H           1624
#define PICTURE_LEFT        ((PANEL_W - PICTURE_W) / 2)
#define PICTURE_TOP         ((PANEL_H - PICTURE_H) / 2)

static bool down[FTS_MAX_FINGERS];
static uint32_t last_x[FTS_MAX_FINGERS], last_y[FTS_MAX_FINGERS];
static uint32_t reports, touches;

static uint32_t
picture_x(uint32_t x)
{
	if (x <= PICTURE_LEFT) {
		return 0;
	}
	x -= PICTURE_LEFT;
	return x >= PICTURE_W ? 65535 : x * 65535 / (PICTURE_W - 1);
}

static uint32_t
picture_y(uint32_t y)
{
	if (y <= PICTURE_TOP) {
		return 0;
	}
	y -= PICTURE_TOP;
	return y >= PICTURE_H ? 65535 : y * 65535 / (PICTURE_H - 1);
}

/*
 * One report turned into what /dev/hakios-touch wants. A finger's slot is six bytes: the event
 * in the top two bits of the first (whose low nibble is x's high bits), x's low byte, the id in
 * the top nibble of the third (whose low nibble is y's high bits), y's low byte, pressure and
 * area. The chip marks a finger lifted with its own event, but a finger that disappears from
 * the report has lifted too.
 */
static void
report(const uint8_t *buffer, uint32_t length)
{
	bool seen[FTS_MAX_FINGERS] = { false };
	static uint32_t shown;

	if (shown < 8) {
		shown++;
		printf("mtk6785touch: report: %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    buffer[0], buffer[1], buffer[2], buffer[3], buffer[4], buffer[5],
		    buffer[6], buffer[7]);
	}

	for (unsigned i = 0; i < FTS_MAX_FINGERS; i++) {
		uint32_t base = FTS_BASE + i * FTS_ONE_FINGER;
		uint32_t event, id, x, y;

		if (base + FTS_ONE_FINGER > length) {
			break;
		}
		event = buffer[base] >> 6;
		id = buffer[base + 2] >> 4;
		if (id >= FTS_MAX_FINGERS) {
			break;                  /* the unused slots the firmware fills with 0xf */
		}
		x = ((uint32_t)(buffer[base] & 0x0f) << 8) | buffer[base + 1];
		y = ((uint32_t)(buffer[base + 2] & 0x0f) << 8) | buffer[base + 3];
		if (x >= PANEL_W) {
			x = PANEL_W - 1;
		}
		if (y >= PANEL_H) {
			y = PANEL_H - 1;
		}
		seen[id] = true;
		if (event == FTS_EVENT_DOWN || event == FTS_EVENT_CONTACT) {
			last_x[id] = picture_x(x);
			last_y[id] = picture_y(y);
			hakios_touch_post(down[id] ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN, id,
			    last_x[id], last_y[id]);
			down[id] = true;
			touches++;
		} else if (event == FTS_EVENT_UP && down[id]) {
			hakios_touch_post(HAKIOS_TOUCH_UP, id, last_x[id], last_y[id]);
			down[id] = false;
		}
	}
	for (unsigned id = 0; id < FTS_MAX_FINGERS; id++) {
		if (down[id] && !seen[id]) {
			hakios_touch_post(HAKIOS_TOUCH_UP, id, last_x[id], last_y[id]);
			down[id] = false;
		}
	}
	reports++;
}

/* ---- power, reset, and the thread that watches the line ---- */

static bool
touch_power_on(void)
{
	uint8_t high = 0, low = 0;

	pin_output(PIN_RESET, false);           /* held in reset while its rail comes up */
	if (!ldo_update(LDO2_VSEL, 0xff, LDO2_2800MV)) {
		return false;
	}
	if (!ldo_update(LDO2_ENABLE, LDO2_ENABLE_BIT, LDO2_ENABLE_BIT)) {
		return false;
	}
	delay(20000);                           /* the vendor's fts_reset_proc(): 20 ms low ... */
	pin_output(PIN_RESET, true);
	delay(200000);                          /* ... then 200 ms before the chip is asked */

	for (unsigned i = 0; i < 20; i++) {
		if (fts_read_reg(FTS_REG_CHIP_ID, &high) &&
		    fts_read_reg(FTS_REG_CHIP_ID2, &low) &&
		    (((uint32_t)high << 8) | low) == FTS_CHIP_ID) {
			return true;
		}
		delay(10000);
	}
	printf("mtk6785touch: the chip does not answer (id %#x %#x)\n", high, low);
	return false;
}

static void
touch_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t report_buffer[1 + FTS_REPORT_LEN];
	uint32_t poll_us = 8000;

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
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
	if (kmem_alloc_contig(kernel_map, &dma_buf, 256, PAGE_MASK, 0, 0,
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

	pin_mode(PIN_SCL0, PIN_FUNC_I2C);
	pin_mode(PIN_SDA0, PIN_FUNC_I2C);
	pin_mode(PIN_SCL5, PIN_FUNC_I2C);
	pin_mode(PIN_SDA5, PIN_FUNC_I2C);
	pin_mode(PIN_IRQ, 0);
	pin_input(PIN_IRQ);
	pin_pull_up(PIN_IRQ);
	pin_mode(PIN_RESET, 0);
	clocks_on();
	i2c_init(&i2c0);
	i2c_init(&i2c5);
	if (!touch_power_on()) {
		return;
	}
	printf("mtk6785touch: the FT5452 is up; its line is %s, looked at every %u us\n",
	    pin_level(PIN_IRQ) ? "idle" : "asserted", poll_us);

	for (unsigned tick = 1;; tick++) {
		while (!pin_level(PIN_IRQ)) {
			if (!fts_report(report_buffer)) {
				break;
			}
			report(report_buffer, sizeof(report_buffer));
		}
		if (tick % (60 * (1000000 / poll_us)) == 0) {
			printf("mtk6785touch: so far %u reports and %u finger positions; the line is %s\n",
			    reports, touches, pin_level(PIN_IRQ) ? "idle" : "asserted");
		}
		delay(poll_us);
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
