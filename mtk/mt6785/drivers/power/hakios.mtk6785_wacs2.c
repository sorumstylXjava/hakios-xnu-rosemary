/* MT6785 pwrap_hal.{c,h}, wait_for_state_idle(), wait_for_state_ready() and pwrap_wacs2(). */
#include "hakios.mtk6785.h"

#define WACS2_CMD        0xc20
#define WACS2_RDATA      0xc24
#define WACS2_VLDCLR     0xc28
#define WACS2_INIT_DONE  (1u << 22)     /* SYS_IDLE2 is bit 23, not the vendor's readiness test */
#define WACS2_FSM(x)     (((x) >> 16) & 7u)
#define WACS2_IDLE       0u
#define WACS2_WFVLDCLR   6u

/* The vendor pwrap_wacs2() takes the same path for a write; pwrap_hal.c clears a stale reply first. */
static bool
wacs2_wait_idle(const struct mtk6785_wacs2 *io)
{
	uint64_t start = io->ticks(io->context);
	uint32_t state;
	bool cleared = false;

	for (;;) {
		state = io->read(io->context, WACS2_RDATA);
		if (!(state & WACS2_INIT_DONE)) {
			return false;
		}
		if (WACS2_FSM(state) == WACS2_IDLE) {
			return true;
		}
		if (WACS2_FSM(state) == WACS2_WFVLDCLR && !cleared) {
			io->write(io->context, WACS2_VLDCLR, 1);
			cleared = true;
		}
		if (io->ticks(io->context) - start >= io->timeout) {
			return false;
		}
	}
}

/*
 * One 16-bit PMIC register write, command format from pwrap_hal.c pwrap_wacs2(): bit 31 set,
 * the register's word address in bits 16..30, the data in bits 0..15. The vendor does not wait
 * for a write to complete; a following read waits for the FSM itself, so the caller verifies.
 */
bool
mtk6785_wacs2_write(const struct mtk6785_wacs2 *io, uint16_t reg, uint16_t value)
{
	if ((reg & 1u) || !wacs2_wait_idle(io)) {
		return false;
	}
	io->write(io->context, WACS2_CMD,
	    (1u << 31) | ((uint32_t)(reg >> 1) << 16) | value);
	return true;
}

bool
mtk6785_wacs2_read(const struct mtk6785_wacs2 *io, uint16_t reg, uint16_t *value)
{
	uint64_t start;
	uint32_t state;
	bool cleared = false;

	if (reg & 1u) {
		return false;
	}
	/* A previous boot or timed-out read may have left a reply. Never use it for a new command. */
	start = io->ticks(io->context);
	for (;;) {
		state = io->read(io->context, WACS2_RDATA);
		if (!(state & WACS2_INIT_DONE)) {
			return false;
		}
		if (WACS2_FSM(state) == WACS2_IDLE) {
			break;
		}
		if (WACS2_FSM(state) == WACS2_WFVLDCLR && !cleared) {
			io->write(io->context, WACS2_VLDCLR, 1);
			cleared = true;
		}
		if (io->ticks(io->context) - start >= io->timeout) {
			return false;
		}
	}

	io->write(io->context, WACS2_CMD, (uint32_t)(reg >> 1) << 16); /* bit 31 clear: read */
	start = io->ticks(io->context);
	do {
		state = io->read(io->context, WACS2_RDATA);
		if (!(state & WACS2_INIT_DONE)) {
			return false;
		}
		if (WACS2_FSM(state) == WACS2_WFVLDCLR) {
			io->write(io->context, WACS2_VLDCLR, 1);
			*value = (uint16_t)state;
			return true;
		}
	} while (io->ticks(io->context) - start < io->timeout);
	return false;
}

/*
 * mt6359-registers.h: RG_BATON_EN, RG_BATON_UNDET_TESTMODE, BATON_DEB_VLD, BATON_DEB,
 * AD_BATON_UNDET. The 4.14 mtk_battery_adc_intf.c uses AD_BATON_UNDET for presence;
 * pmic_initial_setting.c enables BATON first. Require a valid, stable detector without
 * doing that write ourselves. Temperature detect (TDET) is not a presence prerequisite.
 */
int
mtk6785_baton_presence(uint16_t ena, uint16_t test, uint16_t deb_before,
    uint16_t mon_before, uint16_t mon_after, uint16_t deb_after)
{
	const uint16_t valid = 1u << 2, deb = 1u << 0, undet = 1u << 1;

	if (!(ena & 1u) || (test & (1u << 1)) || !(deb_before & valid) ||
	    ((deb_before ^ deb_after) & (valid | deb)) || ((mon_before ^ mon_after) & undet)) {
		return -1;
	}
	return (mon_after & undet) ? 0 : 1;
}
