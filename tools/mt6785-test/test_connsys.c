#include <assert.h>
#include <stdio.h>

#include "hakios.mtk6785.h"

/* Oracle: MT6785 vendor clk-mt6785-pg.c and connectivity/platform/include/mt6785.h. */
#define ACK          (1u << 1)
#define OFF          0x12u    /* ISO | CLK_DIS; domain reset not released */
#define ON           0x0cu    /* the two power requests; not an acknowledgement */
#define OTHER_CTRL   (1u << 22)
#define P1           ((1u << 13) | (1u << 18))
#define P2           (1u << 14)
#define P2_1         (1u << 10)
#define RESET        (1u << 12)
#define OTHER_RESET  0x340u

struct conn_fake {
	uint32_t spm_cfg, ctrl, power[2], req[2], prot[2], rst;
	unsigned reads, writes, power_writes, reset_writes, protect_writes;
	unsigned blocked_on, blocked_off, fail_protect;
	unsigned now, both_at, off_at, protect_at, pending_protect;
	bool lose_protection, reject_assert, reject_restore, lose_isolation;
	bool lose_isolation_during_repair, lose_reset_during_repair;
	bool lose_isolation_after_first_on, lose_reset_after_first_off;
};

static struct conn_fake
cold(void)
{
	return (struct conn_fake){
		.spm_cfg = 1, .ctrl = OFF | OTHER_CTRL, .power = { 0x100u, 0x200u },
		.req = { P1 | P2 | 8, P2_1 | 16 }, .prot = { P1 | P2 | 8, P2_1 | 16 },
		.rst = OTHER_RESET,
	};
}

static bool
protected(const struct conn_fake *f)
{
	return (f->req[0] & f->prot[0] & (P1 | P2)) == (P1 | P2) &&
	       (f->req[1] & f->prot[1] & P2_1) == P2_1;
}

static uint32_t
read_reg(void *context, enum mtk6785_conn_block block, unsigned reg)
{
	struct conn_fake *f = context;

	assert(++f->reads < 2000);   /* even a broken wait must not hang the test */
	switch (block) {
	case MTK6785_CONN_SPM:
		switch (reg) {
		case 0x000: return f->spm_cfg;
		case 0x160: return f->power[0];
		case 0x164: return f->power[1];
		case 0x320: return f->ctrl;
		}
		break;
	case MTK6785_CONN_INFRA:
		switch (reg) {
		case 0x220: return f->req[0];
		case 0x228: return f->prot[0];
		case 0x250: return f->req[1];
		case 0x258: return f->prot[1];
		}
		break;
	case MTK6785_CONN_RGU:
		if (reg == 0x18) {
			return f->rst | 0x11000000u;   /* writes must supply the key, not echo the high byte */
		}
		break;
	}
	assert(!"non-CONN read");
	return 0;
}

static void
write_reg(void *context, enum mtk6785_conn_block block, unsigned reg, uint32_t value)
{
	struct conn_fake *f = context;
	++f->writes;
	if (block == MTK6785_CONN_RGU) {
		assert(reg == 0x18 && (value & ~RESET) == (0x88000000u | OTHER_RESET));
		++f->reset_writes;
		if (value & RESET) {
			assert(!(f->ctrl & ON) && !((f->power[0] | f->power[1]) & ACK));
			/* TOPRGU is AP-side: the reset may be held before the bus is protected, cold as it is */
			assert(protected(f) || !((f->power[0] | f->power[1]) & ACK));
			if (!f->reject_assert) {
				f->rst |= RESET;
			}
		} else {
			assert(f->ctrl == (OFF | OTHER_CTRL) && !((f->power[0] | f->power[1]) & ACK));
			assert(protected(f));
			if (!f->reject_restore) {
				f->rst &= ~RESET;
			}
		}
	} else if (block == MTK6785_CONN_SPM) {
		static const uint32_t order[] = { 4, ON, 8, 0 };
		assert(reg == 0x320 && (value & ~ON) == (OFF | OTHER_CTRL));
		assert((f->rst & RESET) && protected(f));
		assert(f->power_writes < sizeof(order) / sizeof(order[0]));
		assert((value & ON) == order[f->power_writes++]);
		f->ctrl = value;
		if ((value & ON) == 4 && f->lose_isolation_after_first_on) {
			f->ctrl &= ~2u;
		} else if ((value & ON) == ON) {
			f->both_at = f->now;
			if (f->lose_protection) {
				f->prot[0] &= ~(P1 | P2);
				f->prot[1] &= ~P2_1;
			}
			if (f->lose_isolation) {
				f->ctrl &= ~2u;
			}
		} else if ((value & ON) == 8) {
			/* A good round-trip must wait for the slower bank, not just the first ACK. */
			assert(f->now - f->both_at >= (f->blocked_on ? 1000 : 40));
			if (f->lose_reset_after_first_off) {
				f->rst &= ~RESET;
			}
		} else if (!(value & ON)) {
			f->off_at = f->now;
		}
	} else {
		assert(block == MTK6785_CONN_INFRA && (f->rst & RESET));
		/* protection is written before the first power request and again after it is lost */
		assert(f->lose_protection || (f->ctrl & ON) == 0);
		assert(f->pending_protect == 0);
		switch (++f->protect_writes) {
		case 1:
			assert(reg == 0x2a0 && value == P1);
			break;
		case 2:
			assert(reg == 0x2a0 && value == P2 && (f->prot[0] & P1) == P1);
			break;
		case 3:
			assert(reg == 0x2a8 && value == P2_1 && (f->prot[0] & P2) == P2);
			break;
		default:
			assert(!"unexpected protection write");
		}
		f->req[reg == 0x2a8] |= value;
		f->pending_protect = f->protect_writes;
		f->protect_at = f->now;
	}
}

static void
advance(void *context, unsigned us)
{
	struct conn_fake *f = context;
	f->now += us;
	assert(f->now <= 5000);
	for (unsigned i = 0; i < 2; ++i) {
		if ((f->ctrl & ON) == ON && f->now - f->both_at >= (i + 1) * 20 &&
		    !(f->blocked_on & (1u << i))) {
			f->power[i] |= ACK;
		}
		if (!(f->ctrl & ON) && f->now - f->off_at >= (i + 1) * 20 &&
		    !(f->blocked_off & (1u << i))) {
			f->power[i] &= ~ACK;
		}
	}
	if (f->pending_protect && f->pending_protect != f->fail_protect && f->now - f->protect_at >= 20) {
		static const uint32_t masks[] = { P1, P2, P2_1 };
		f->prot[f->pending_protect == 3] |= masks[f->pending_protect - 1];
		if (f->pending_protect == 3 && f->lose_isolation_during_repair) {
			f->ctrl &= ~2u;
		}
		if (f->pending_protect == 3 && f->lose_reset_during_repair) {
			f->rst &= ~RESET;
		}
		f->pending_protect = 0;
	}
}

static struct mtk6785_conn_result
run(struct conn_fake *f)
{
	const struct mtk6785_conn_io io = { f, read_reg, write_reg, advance };
	return mtk6785_conn_ap_cycle(&io);
}

static void
expect(struct mtk6785_conn_result result, enum mtk6785_conn_stage test, enum mtk6785_conn_stage cleanup)
{
	assert(result.test == test && result.cleanup == cleanup);
}

static void
test_refusals(void)
{
	for (unsigned inherited = 1; inherited <= 3; ++inherited) {
		struct conn_fake f = cold();
		f.power[0] |= (inherited & 1) ? ACK : 0;
		f.power[1] |= (inherited & 2) ? ACK : 0;
		expect(run(&f), MTK6785_CONN_NOT_COLD, MTK6785_CONN_OK);
		assert(f.writes == 0);
	}
	for (unsigned bit = 0; bit < 5; ++bit) {
		struct conn_fake f = cold();
		f.ctrl ^= 1u << bit;
		expect(run(&f), MTK6785_CONN_NOT_COLD, MTK6785_CONN_OK);
		assert(f.writes == 0);
	}
	struct conn_fake f = cold();
	f.spm_cfg = 0;
	expect(run(&f), MTK6785_CONN_SPM_DISABLED, MTK6785_CONN_OK);
	assert(f.writes == 0);
}

/* The state the phone's boot chain leaves, measured by the loader's read-only dump on 2026-12-11:
 * CONN cold and isolated, no protection requested, bits 18 and 10 acknowledged anyway, and the
 * MCU reset released. The run must establish what it needs before any power request. */
static struct conn_fake
cold_as_left_by_lk(void)
{
	struct conn_fake f = cold();

	f.req[0] = f.req[1] = 0;
	f.prot[0] = 1u << 18;
	f.prot[1] = 1u << 10;
	f.rst = OTHER_RESET;           /* released */
	return f;
}

static void
test_establish_protection(void)
{
	struct conn_fake f = cold_as_left_by_lk();
	expect(run(&f), MTK6785_CONN_OK, MTK6785_CONN_OK);
	assert(f.protect_writes == 3 && f.reset_writes == 2);
	assert(f.power_writes == 4 && protected(&f));
	assert(f.ctrl == (OFF | OTHER_CTRL) && f.rst == OTHER_RESET);
	f = cold_as_left_by_lk();
	f.rst |= RESET;                /* reset already held: only the protection is written */
	expect(run(&f), MTK6785_CONN_OK, MTK6785_CONN_OK);
	assert(f.protect_writes == 3 && f.reset_writes == 0 && protected(&f));
}

static void
test_cycle(void)
{
	for (unsigned inherited_reset = 0; inherited_reset <= 1; ++inherited_reset) {
		struct conn_fake f = cold();
		f.rst |= inherited_reset ? RESET : 0;
		expect(run(&f), MTK6785_CONN_OK, MTK6785_CONN_OK);
		assert(f.rst == (OTHER_RESET | (inherited_reset ? RESET : 0)));
		assert(f.power_writes == 4 && f.reset_writes == (inherited_reset ? 0u : 2u));
		assert(f.now == 80 && protected(&f) && f.protect_writes == 0);
		assert(f.ctrl == (OFF | OTHER_CTRL) && f.power[0] == 0x100u && f.power[1] == 0x200u);
	}
}

static void
test_timeouts(void)
{
	for (unsigned bank = 1; bank <= 2; ++bank) {
		struct conn_fake f = cold();
		f.blocked_on = bank;
		expect(run(&f), MTK6785_CONN_ON_TIMEOUT, MTK6785_CONN_OK);
		assert(f.now > 1000 && f.now <= 1040 && f.ctrl == (OFF | OTHER_CTRL));
		assert(f.rst == OTHER_RESET && protected(&f));
		f = cold();
		f.blocked_off = bank;
		expect(run(&f), MTK6785_CONN_OK, MTK6785_CONN_OFF_TIMEOUT);
		assert(f.now == 1040 && f.reset_writes == 1 && (f.rst & RESET));
	}
}

static void
test_protection_rollback(void)
{
	struct conn_fake f = cold();
	f.lose_protection = true;
	expect(run(&f), MTK6785_CONN_UNPROTECTED, MTK6785_CONN_OK);
	assert(f.protect_writes == 3 && f.power_writes == 4 && protected(&f));
	assert(f.rst == OTHER_RESET && f.now == 140);
	for (unsigned step = 1; step <= 3; ++step) {
		f = cold();
		f.lose_protection = true;
		f.fail_protect = step;
		expect(run(&f), MTK6785_CONN_UNPROTECTED, MTK6785_CONN_UNPROTECTED);
		assert(f.protect_writes == step && f.power_writes == 2 && (f.rst & RESET));
		assert(f.now == 1040 + (step - 1) * 20);
	}
	f = cold();
	f.lose_protection = f.lose_isolation_during_repair = true;
	expect(run(&f), MTK6785_CONN_UNPROTECTED, MTK6785_CONN_HOLD_LOST);
	assert(f.protect_writes == 3 && f.power_writes == 2 && (f.rst & RESET));
	f = cold();
	f.lose_protection = f.lose_reset_during_repair = true;
	expect(run(&f), MTK6785_CONN_UNPROTECTED, MTK6785_CONN_HOLD_LOST);
	assert(f.protect_writes == 3 && f.power_writes == 2 && f.reset_writes == 1);
}

static void
test_request_guards(void)
{
	struct conn_fake f = cold();
	f.lose_isolation_after_first_on = true;
	expect(run(&f), MTK6785_CONN_HOLD_LOST, MTK6785_CONN_HOLD_LOST);
	assert(f.power_writes == 1 && f.reset_writes == 1 && (f.ctrl & ON) == 4);
	f = cold();
	f.lose_reset_after_first_off = true;
	expect(run(&f), MTK6785_CONN_OK, MTK6785_CONN_HOLD_LOST);
	assert(f.power_writes == 3 && f.reset_writes == 1 && (f.ctrl & ON) == 8);
}

static void
test_reset_failures(void)
{
	struct conn_fake f = cold();
	f.reject_assert = true;
	expect(run(&f), MTK6785_CONN_RESET_ASSERT, MTK6785_CONN_OK);
	assert(f.writes == 1 && f.power_writes == 0 && !(f.rst & RESET));
	f = cold();
	f.reject_restore = true;
	expect(run(&f), MTK6785_CONN_OK, MTK6785_CONN_RESET_RESTORE);
	assert(f.writes == 6 && f.power_writes == 4 && (f.rst & RESET));
	f = cold();
	f.lose_isolation = true;
	expect(run(&f), MTK6785_CONN_HOLD_LOST, MTK6785_CONN_HOLD_LOST);
	assert(f.power_writes == 2 && f.reset_writes == 1 && (f.rst & RESET));
}

int
main(void)
{
	test_refusals();
	test_establish_protection();
	test_cycle();
	test_timeouts();
	test_protection_rollback();
	test_request_guards();
	test_reset_failures();
	puts("MT6785 CONNSYS isolated AP cycle: all tests passed");
	return 0;
}
