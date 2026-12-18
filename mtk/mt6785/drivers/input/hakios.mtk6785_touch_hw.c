/* Polled FT5452 transport: MT6785 pins, clocks, I2C/AP-DMA and the MT6360 wire protocol. */
#include "hakios.mtk6785.h"

/* pinctrl-mt6785.c DIR/DO banks; mtk_hw_set_value_race_free() uses SET +4 and CLR +8. */
#define GPIO_DIR_SET(pin)   (0x004 + ((pin) / 32) * 0x10)
#define GPIO_DIR_CLR(pin)   (0x008 + ((pin) / 32) * 0x10)
#define GPIO_DOUT_SET(pin)  (0x104 + ((pin) / 32) * 0x10)
#define GPIO_DOUT_CLR(pin)  (0x108 + ((pin) / 32) * 0x10)

void
mtk6785_touch_gpio_input(const struct mtk6785_touch_mmio *io, unsigned pin)
{
	io->write(io->context, GPIO_DIR_CLR(pin), 1u << (pin % 32)); /* MTK_INPUT = 0 */
}

void
mtk6785_touch_gpio_output(const struct mtk6785_touch_mmio *io, unsigned pin, bool high)
{
	uint32_t bit = 1u << (pin % 32);

	/* pinctrl-paris.c mtk_gpio_direction_output(): load the latch before enabling the driver. */
	io->write(io->context, high ? GPIO_DOUT_SET(pin) : GPIO_DOUT_CLR(pin), bit);
	io->write(io->context, GPIO_DIR_SET(pin), bit); /* MTK_OUTPUT = 1 */
}

/* clk-mt6785.c's TOP_MUX_AXI/I2C and GATE_INFRA0/1/2. Enables are active-low. */
#define TOP_CK_CFG_0        0x020
#define TOP_CK_CFG_0_CLR    0x028
#define TOP_CK_CFG_9        0x0b0
#define TOP_CK_CFG_9_CLR    0x0b8
#define TOP_I2C_UPDATE      0x008
#define AXI_SEL_FIELD       0x3u
#define AXI_SEL_GATE        (1u << 7)
#define I2C_SEL_FIELD       0x3u
#define I2C_SEL_GATE        (1u << 7)
#define I2C_SEL_UPDATE      (1u << 5)
#define INFRA0_CG_CLR       0x084
#define INFRA1_CG_CLR       0x08c
#define INFRA2_CG_CLR       0x0a8
#define INFRA0_CG_STA       0x090
#define INFRA1_CG_STA       0x094
#define INFRA2_CG_STA       0x0ac
#define INFRA_I2C0_CG       (1u << 11)
#define INFRA_AP_DMA_CG     (1u << 18)
#define INFRA_I2C5_CG       (1u << 18)

bool
mtk6785_touch_clocks_on(const struct mtk6785_touch_mmio *top, const struct mtk6785_touch_mmio *infra,
    struct mtk6785_touch_clocks *state)
{
	uint32_t i2c = top->read(top->context, TOP_CK_CFG_9);

	state->axi_before = top->read(top->context, TOP_CK_CFG_0);
	/* AP-DMA uses the shared, critical AXI clock. Enable its gate only, never switch parent. */
	if (state->axi_before & AXI_SEL_GATE) {
		top->write(top->context, TOP_CK_CFG_0_CLR, AXI_SEL_GATE);
	}
	if (i2c & (I2C_SEL_FIELD | I2C_SEL_GATE)) {
		top->write(top->context, TOP_CK_CFG_9_CLR, I2C_SEL_FIELD | I2C_SEL_GATE); /* clk26m */
		if (i2c & I2C_SEL_FIELD) {
			top->write(top->context, TOP_I2C_UPDATE, I2C_SEL_UPDATE);
		}
	}
	infra->write(infra->context, INFRA0_CG_CLR, INFRA_I2C0_CG);
	infra->write(infra->context, INFRA1_CG_CLR, INFRA_AP_DMA_CG);
	infra->write(infra->context, INFRA2_CG_CLR, INFRA_I2C5_CG);

	state->axi_after = top->read(top->context, TOP_CK_CFG_0);
	state->i2c_after = top->read(top->context, TOP_CK_CFG_9);
	state->cg[0] = infra->read(infra->context, INFRA0_CG_STA);
	state->cg[1] = infra->read(infra->context, INFRA1_CG_STA);
	state->cg[2] = infra->read(infra->context, INFRA2_CG_STA);
	return (state->axi_after & (AXI_SEL_GATE | AXI_SEL_FIELD)) == (state->axi_before & AXI_SEL_FIELD) &&
	       !(state->i2c_after & (I2C_SEL_FIELD | I2C_SEL_GATE)) &&
	       !(state->cg[0] & INFRA_I2C0_CG) && !(state->cg[1] & INFRA_AP_DMA_CG) &&
	       !(state->cg[2] & INFRA_I2C5_CG);
}

/* i2c-mtk.h, DMA_REGS_OFFSET; i2c-mtk.c mt_i2c_init_hw() waits 5 us for EN to fall. */
#define DMA_INT_FLAG       0x00
#define DMA_INT_EN         0x04
#define DMA_EN             0x08
#define DMA_RST            0x0c
#define DMA_WARM_RST       1u

bool
mtk6785_i2c_dma_reset(const struct mtk6785_touch_mmio *io, void (*delay_us)(unsigned))
{
	io->write(io->context, DMA_INT_EN, 0);
	io->write(io->context, DMA_RST, DMA_WARM_RST);
	delay_us(5);
	io->write(io->context, DMA_RST, 0);
	if (io->read(io->context, DMA_EN) != 0) {
		return false;
	}
	io->write(io->context, DMA_INT_FLAG, 0);
	return true;
}

/*
 * rosemary/cust.dtsi: open-drain 400 kHz (I2C0), push-pull HS up to 3.4 MHz (I2C5).
 * i2c-mtk.c i2c_set_speed()/mt_i2c_do_transfer(), at clk26m / 5 (mt6785.dts clock-div):
 * - Fast mode 45% duty chooses step 6 high, 8 low, then sets TIMING's timeout bit.
 * - HS entry uses step 7; the high-speed phase chooses sample=1, step=1 (nominal 2.6 MHz).
 * - HW_TIMEOUT = ceil(5200 * 2 / (LTIMING low step + 1)) for both (low sample field zero).
 */
#define I2C_CONTROL_RS          (1u << 1)
#define I2C_CONTROL_CLK_EXT_EN  (1u << 3)
#define I2C_CONTROL_ACKERR_EN   (1u << 5)

const struct mtk6785_i2c_timing *
mtk6785_touch_i2c_timing(bool subpmic)
{
	static const struct mtk6785_i2c_timing i2c0 = {
		.io = 0x0003, .control = I2C_CONTROL_ACKERR_EN | I2C_CONTROL_CLK_EXT_EN,
		.timing = 0x0007, .ltiming = 0x0008, .hs = 0, .hw_timeout = 0x0484, .ext = 0x1801,
	};
	static const struct mtk6785_i2c_timing i2c5 = {
		.io = 0x0000, .control = I2C_CONTROL_ACKERR_EN | I2C_CONTROL_RS,
		.timing = 0x0007, .ltiming = 0x8407, .hs = 0x0085, .hw_timeout = 0x0514, .ext = 0x0a0f,
	};
	return subpmic ? &i2c5 : &i2c0;
}

/* i2c-mtk.h: RS_MULTI (bit 4) is neither completion nor an error. */
#define I2C_TRANSAC_COMP    (1u << 0)
#define I2C_ACKERR          (1u << 1)
#define I2C_HS_NACKERR      (1u << 2)
#define I2C_ARB_LOST        (1u << 3)
#define I2C_TIMEOUT         (1u << 5)
#define I2C_DMAERR          (1u << 6)
#define I2C_IBI             (1u << 7)
#define I2C_BUS_ERR         (1u << 8)
#define I2C_ERRORS          (I2C_ACKERR | I2C_HS_NACKERR | I2C_ARB_LOST | I2C_TIMEOUT | \
			     I2C_DMAERR | I2C_IBI | I2C_BUS_ERR)

enum mtk6785_i2c_result
mtk6785_i2c_wait(const struct mtk6785_i2c_poll *poll, uint16_t *status)
{
	uint64_t start = poll->ticks(poll->context);

	for (;;) {
		*status = poll->status(poll->context);
		if (*status & I2C_ERRORS) {
			return MTK6785_I2C_ERROR;
		}
		if (*status & I2C_TRANSAC_COMP) {
			if (!poll->dma_busy) {
				return MTK6785_I2C_DONE;
			}
			if (!poll->dma_busy(poll->context)) {
				/* Completion on the bus is not completion of the DMA writes to RAM. */
				*status = poll->status(poll->context);
				if (*status & I2C_ERRORS) {
					return MTK6785_I2C_ERROR;
				}
				if (*status & I2C_TRANSAC_COMP) {
					return MTK6785_I2C_DONE;
				}
			}
		}
		if (poll->ticks(poll->context) - start >= poll->timeout) {
			return MTK6785_I2C_EXPIRED;
		}
		poll->pause(poll->context);
	}
}

/* mt6360/ldo/mt6360_ldo_i2c.c: crc8_populate_msb(table, 0x7), initial CRC 0. */
static uint8_t
ldo_crc8(uint8_t addr, uint8_t reg, uint8_t value)
{
	const uint8_t bytes[] = { addr, reg, value };
	uint8_t crc = 0;

	for (unsigned i = 0; i < sizeof(bytes); i++) {
		crc ^= bytes[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc << 1) ^ ((crc & 0x80) ? 0x07 : 0);
		}
	}
	return crc;
}

bool
mtk6785_ldo_write_msg(uint8_t reg, uint8_t value, uint8_t msg[MT6360_LDO_WRITE_LEN])
{
	if (reg & 0xc0) {
		return false;                 /* bits 7:6 encode length minus one */
	}
	msg[0] = reg;
	msg[1] = value;
	msg[2] = ldo_crc8(MT6360_LDO_ADDR << 1, reg, value);
	/* Vendor writes len + 2 data bytes. I2C block emulation adds the command, not a count byte. */
	msg[3] = 0;
	return true;
}

bool
mtk6785_ldo_read_value(uint8_t reg, const uint8_t msg[MT6360_LDO_READ_LEN], uint8_t *value)
{
	if ((reg & 0xc0) || ldo_crc8((MT6360_LDO_ADDR << 1) | 1, reg, msg[0]) != msg[1]) {
		return false;
	}
	*value = msg[0];
	return true;
}
