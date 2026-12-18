/*
 * Isolated AP CONN switch diagnostic, not the WMT power-on sequence. Follow the
 * MT6785 CCF switch order in clk-mt6785-pg.c:spm_mtcmos_ctrl_conn(), but stop at
 * the two power ACKs. Never release domain reset, isolation, clock gate or bus
 * protection. Supplies, XO, pinmux, CCIF and all radio-side MMIO are out of scope.
 *
 * The phone leaves CONN cold and isolated with no bus protection requested: the
 * loader's read-only dump of 2026-12-11 shows CTRL 0x12, requests 0x0/0x0 and the
 * acknowledgement bits of 18 and 10 set anyway (an acknowledgement is not a
 * request). So the run establishes the protection itself, in the order the vendor
 * uses on its way down -- reset asserted first, then one SET per step with its
 * acknowledgement, and only then a power request.
 */
#include "hakios.mtk6785.h"

/* mtk_spm_reg.h: POWERON_CONFIG_EN.BCLK_CG_EN (read only, shared with other domains). */
#define BCLK_CG_EN    (1u << 0)
/* clk-mt6785-pg.c: CONN_PWR_CON. */
#define PWR_RST_B     (1u << 0)
#define PWR_ISO       (1u << 1)
#define PWR_ON        (1u << 2)
#define PWR_ON_2ND    (1u << 3)
#define PWR_CLK_DIS   (1u << 4)
#define PWR_REQUESTS  (PWR_ON | PWR_ON_2ND)
#define HOLD_MASK     (PWR_RST_B | PWR_ISO | PWR_CLK_DIS)
#define HOLD_ISOLATED (PWR_ISO | PWR_CLK_DIS)
/* platform/include/mt6785.h: CONSYS_CPU_SW_RST_BIT and CONSYS_CPU_SW_RST_CTRL_KEY. */
#define CPU_SW_RST    (1u << 12)
#define CPU_RST_KEY   (0x88u << 24)
#define CPU_KEY_MASK  (0xffu << 24)

/* Local wait budget, not a claim about the hardware's timing. */
#define POLL_US       10u
#define WAIT_US       1000u

struct protect_step {
	unsigned req, ack, set;
	uint32_t mask;
};

/* SET order on shutdown (with an ACK after each SET), from clk-mt6785-pg.c. */
static const struct protect_step protect_steps[] = {
	{ MTK6785_CONN_PROT_REQ,  MTK6785_CONN_PROT_ACK,  0x2a0, MTK6785_CONN_PROT_STEP1 },
	{ MTK6785_CONN_PROT_REQ,  MTK6785_CONN_PROT_ACK,  0x2a0, MTK6785_CONN_PROT_STEP2 },
	{ MTK6785_CONN_PROT_REQ2, MTK6785_CONN_PROT_ACK2, 0x2a8, MTK6785_CONN_PROT_MASK2 },
};

static bool
power_matches(const struct mtk6785_conn_io *io, bool on)
{
	uint32_t a = io->read(io->context, MTK6785_CONN_SPM, MTK6785_CONN_PWR_STATUS);
	uint32_t b = io->read(io->context, MTK6785_CONN_SPM, MTK6785_CONN_PWR_STATUS2);
	uint32_t want = on ? MTK6785_CONN_PWR_ACK : 0;
	uint32_t ctrl = io->read(io->context, MTK6785_CONN_SPM, MTK6785_CONN_PWR_CTRL);

	return (a & MTK6785_CONN_PWR_ACK) == want && (b & MTK6785_CONN_PWR_ACK) == want &&
	       (ctrl & PWR_REQUESTS) == (on ? PWR_REQUESTS : 0);
}

static bool
wait_power(const struct mtk6785_conn_io *io, bool on)
{
	for (unsigned us = 0; ; us += POLL_US) {
		if (power_matches(io, on)) {
			return true;
		}
		if (us >= WAIT_US) {
			return false;
		}
		io->delay_us(io->context, POLL_US);
	}
}

static bool
protect_matches(const struct mtk6785_conn_io *io, const struct protect_step *step)
{
	uint32_t req = io->read(io->context, MTK6785_CONN_INFRA, step->req);
	uint32_t ack = io->read(io->context, MTK6785_CONN_INFRA, step->ack);

	return (req & ack & step->mask) == step->mask;
}

static bool
isolated(uint32_t ctrl)
{
	return (ctrl & HOLD_MASK) == HOLD_ISOLATED;
}

static bool
mcu_reset_held(const struct mtk6785_conn_io *io)
{
	return (io->read(io->context, MTK6785_CONN_RGU, MTK6785_CONN_CPU_SW_RST) & CPU_SW_RST) != 0;
}

static bool
holds_match(const struct mtk6785_conn_io *io)
{
	return isolated(io->read(io->context, MTK6785_CONN_SPM, MTK6785_CONN_PWR_CTRL)) && mcu_reset_held(io);
}

static enum mtk6785_conn_stage
protect_bus(const struct mtk6785_conn_io *io, bool restore)
{
	for (unsigned i = 0; i < sizeof(protect_steps) / sizeof(protect_steps[0]); ++i) {
		const struct protect_step *step = &protect_steps[i];
		if (protect_matches(io, step)) {
			continue;
		}
		if (!restore) {
			return MTK6785_CONN_UNPROTECTED;
		}
		if (!holds_match(io)) {
			return MTK6785_CONN_HOLD_LOST;
		}
		io->write(io->context, MTK6785_CONN_INFRA, step->set, step->mask);
		for (unsigned us = 0; !protect_matches(io, step); us += POLL_US) {
			if (us >= WAIT_US) {
				return MTK6785_CONN_UNPROTECTED;
			}
			io->delay_us(io->context, POLL_US);
		}
	}
	return MTK6785_CONN_OK;
}

static bool
set_mcu_reset(const struct mtk6785_conn_io *io, bool hold)
{
	uint32_t reg = io->read(io->context, MTK6785_CONN_RGU, MTK6785_CONN_CPU_SW_RST);
	uint32_t value = (reg & ~(CPU_KEY_MASK | CPU_SW_RST)) | CPU_RST_KEY | (hold ? CPU_SW_RST : 0);

	io->write(io->context, MTK6785_CONN_RGU, MTK6785_CONN_CPU_SW_RST, value);
	return mcu_reset_held(io) == hold;
}

static enum mtk6785_conn_stage
power_request(const struct mtk6785_conn_io *io, uint32_t bit, bool on)
{
	/* Repair can wait on ACKs. Recheck all holds at each switch write, not just before repair. */
	enum mtk6785_conn_stage protection = protect_bus(io, false);
	if (protection != MTK6785_CONN_OK) {
		return protection;
	}
	if (!mcu_reset_held(io)) {
		return MTK6785_CONN_HOLD_LOST;
	}
	uint32_t ctrl = io->read(io->context, MTK6785_CONN_SPM, MTK6785_CONN_PWR_CTRL);
	if (!isolated(ctrl)) {
		return MTK6785_CONN_HOLD_LOST;
	}
	uint32_t next = on ? ctrl | bit : ctrl & ~bit;

	if (next != ctrl) {
		io->write(io->context, MTK6785_CONN_SPM, MTK6785_CONN_PWR_CTRL, next);
	}
	return MTK6785_CONN_OK;
}

static enum mtk6785_conn_stage
power_down(const struct mtk6785_conn_io *io, bool restore_reset)
{
	/* Do not cut power under an unacknowledged bus, nor release reset to recover. */
	if (!holds_match(io)) {
		return MTK6785_CONN_HOLD_LOST;
	}
	enum mtk6785_conn_stage stage = protect_bus(io, true);
	if (stage == MTK6785_CONN_OK) {
		stage = power_request(io, PWR_ON, false);
	}
	if (stage == MTK6785_CONN_OK) {
		stage = power_request(io, PWR_ON_2ND, false);
	}
	if (stage != MTK6785_CONN_OK) {
		return stage;
	}
	if (!wait_power(io, false)) {
		return MTK6785_CONN_OFF_TIMEOUT;
	}
	if (!holds_match(io)) {
		return MTK6785_CONN_HOLD_LOST;
	}
	stage = protect_bus(io, false);
	if (stage != MTK6785_CONN_OK) {
		return stage;
	}
	if (restore_reset && !set_mcu_reset(io, false)) {
		return MTK6785_CONN_RESET_RESTORE;
	}
	return MTK6785_CONN_OK;
}

struct mtk6785_conn_result
mtk6785_conn_ap_cycle(const struct mtk6785_conn_io *io)
{
	if (!power_matches(io, false) || !isolated(io->read(io->context, MTK6785_CONN_SPM, MTK6785_CONN_PWR_CTRL))) {
		return (struct mtk6785_conn_result){ MTK6785_CONN_NOT_COLD, MTK6785_CONN_OK };
	}
	if (!(io->read(io->context, MTK6785_CONN_SPM, MTK6785_CONN_SPM_CONFIG) & BCLK_CG_EN)) {
		return (struct mtk6785_conn_result){ MTK6785_CONN_SPM_DISABLED, MTK6785_CONN_OK };
	}
	/* Reset before the bus is protected, protection before any power request (vendor order). */
	bool restore_reset = !mcu_reset_held(io);
	if (restore_reset && !set_mcu_reset(io, true)) {
		return (struct mtk6785_conn_result){ MTK6785_CONN_RESET_ASSERT, MTK6785_CONN_OK };
	}
	enum mtk6785_conn_stage test = protect_bus(io, true);
	if (test == MTK6785_CONN_OK) {
		test = power_request(io, PWR_ON, true);
	}
	if (test == MTK6785_CONN_OK) {
		test = power_request(io, PWR_ON_2ND, true);
	}
	if (test == MTK6785_CONN_OK) {
		if (!wait_power(io, true)) {
			test = MTK6785_CONN_ON_TIMEOUT;
		} else if (!holds_match(io)) {
			test = MTK6785_CONN_HOLD_LOST;
		} else {
			test = protect_bus(io, false);
		}
	}
	return (struct mtk6785_conn_result){ test, power_down(io, restore_reset) };
}
