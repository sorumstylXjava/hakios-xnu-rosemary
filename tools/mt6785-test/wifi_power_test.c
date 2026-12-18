#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hakios.mtk6785_connsys_power.h"

#define NREG 128

struct fake {
	uint64_t pa[NREG];
	uint32_t val[NREG];
	unsigned n;
	uint16_t pmic[0x2000];
	bool pmic_fail_read;
	bool never_ack_power;
	bool patch_ok;
	uint32_t req0, ack0, req1, ack1;
	unsigned seq, first_pmic, first_pin, first_rgu, first_gate, first_ctrl, first_pericfg;
	unsigned spm_writes_before_pmic_fail;
};

static uint32_t *
slot(struct fake *f, uint64_t pa)
{
	for (unsigned i = 0; i < f->n; i++) {
		if (f->pa[i] == pa) {
			return &f->val[i];
		}
	}
	f->pa[f->n] = pa;
	f->val[f->n] = 0;
	return &f->val[f->n++];
}

static bool
domain_on_now(struct fake *f)
{
	uint32_t c = *slot(f, 0x10006320ULL);
	return (c & (1u << 2)) && (c & (1u << 3)) && !f->never_ack_power;
}

static uint32_t
f_read(void *ctx, uint64_t pa)
{
	struct fake *f = ctx;

	switch (pa) {
	case 0x10006160ULL:
	case 0x10006164ULL: return domain_on_now(f) ? 2u : 0u;
	case 0x10001220ULL: return f->req0;
	case 0x10001228ULL: return f->ack0;
	case 0x10001250ULL: return f->req1;
	case 0x10001258ULL: return f->ack1;
	case 0x10007018ULL: return *slot(f, pa) & 0x00ffffffu;
	case 0x180b1010ULL: return (domain_on_now(f) && (*slot(f, 0x10003438ULL) & 1u)) ? 0x10020600u : 0xffffffffu;
	case 0x18002600ULL: return (!(*slot(f, 0x10007018ULL) & (1u << 12)) && domain_on_now(f)) ? 0x1d1eu : 0u;
	default: return *slot(f, pa);
	}
}

static void
f_write(void *ctx, uint64_t pa, uint32_t v)
{
	struct fake *f = ctx;
	unsigned s = ++f->seq;

	if (pa >= 0x10005000ULL && pa < 0x10006000ULL && !f->first_pin) f->first_pin = s;
	if (pa == 0x11ea0000ULL && !f->first_pin) f->first_pin = s;
	if (pa == 0x10007018ULL && !f->first_rgu) f->first_rgu = s;
	if (pa == 0x100010c4ULL && !f->first_gate) f->first_gate = s;
	if (pa == 0x10006320ULL && !f->first_ctrl) f->first_ctrl = s;
	if (pa == 0x10003438ULL && !f->first_pericfg) f->first_pericfg = s;
	switch (pa) {
	case 0x100012a0ULL: f->req0 |= v; f->ack0 |= v; return;
	case 0x100012a4ULL: f->req0 &= ~v; f->ack0 &= ~v | (1u << 18); return;
	case 0x100012a8ULL: f->req1 |= v; f->ack1 |= v; return;
	case 0x100012acULL: f->req1 &= ~v; f->ack1 &= ~v | (1u << 10); return;
	default: *slot(f, pa) = v; return;
	}
}

static bool
f_pmic_read(void *ctx, uint16_t reg, uint16_t *v)
{
	struct fake *f = ctx;

	if (f->pmic_fail_read) {
		return false;
	}
	*v = f->pmic[reg];
	return true;
}

static bool
f_pmic_write(void *ctx, uint16_t reg, uint16_t v)
{
	struct fake *f = ctx;

	if (!f->first_pmic) f->first_pmic = ++f->seq;
	f->pmic[reg] = v;
	return true;
}

static void f_delay(void *ctx, unsigned us) { (void)ctx; (void)us; }
static void f_log(void *ctx, const char *w, uint32_t a, uint32_t b) { (void)ctx; (void)w; (void)a; (void)b; }

static bool
f_patch(void *ctx, const struct mtk6785_wifi_io *io)
{
	(void)io;
	return ((struct fake *)ctx)->patch_ok;
}

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static void
init(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	*slot(f, 0x10006320ULL) = 0x12;
	f->ack0 = 1u << 18;
	f->ack1 = 1u << 10;
	f->pmic[0x1c2a] = 0x1c24;
	f->pmic[0x1c2e] = 0x0000;
	f->pmic[0x1c34] = 0x0000;
	f->pmic[0x1be8] = 0x0000;
	f->pmic[0x1f98] = 0x0a00;
	f->pmic[0x1c08] = 0x1c24;
	f->pmic[0x1c0c] = 0x0000;
	f->pmic[0x1c12] = 0x0000;
	f->pmic[0x1c18] = 0x0000;
	f->pmic[0x1f9c] = 0x0600;
	*slot(f, 0x10005430ULL) = 0xdead1234;
	*slot(f, 0x10005440ULL) = 0xabc00055;
	*slot(f, 0x11ea0000ULL) = 0x12345678;
	*slot(f, 0x10003438ULL) = 0;
}

static struct mtk6785_wifi_io
make_io(struct fake *f)
{
	struct mtk6785_wifi_io io = { f, f_read, f_write, f_pmic_read, f_pmic_write, f_delay, f_log };
	return io;
}

static void
test_cycle_restores(void)
{
	struct fake f, ref;
	struct mtk6785_wifi_snap snap;
	struct mtk6785_wifi_report rep;
	struct mtk6785_wifi_io io;
	enum mtk6785_wifi_status st;

	init(&f);
	init(&ref);
	io = make_io(&f);
	mtk6785_wifi_snapshot(&io, &snap);
	st = mtk6785_wifi_on(&io, NULL, NULL, &rep);
	CHECK(st == MTK6785_WIFI_OK);
	CHECK(rep.ip_ver == 0x10020600u);
	CHECK(f.pmic[0x1c2a] & 1);
	CHECK(f.pmic[0x1be8] & 0x8000);
	CHECK(f.pmic[0x1c18] & 0x8000);
	CHECK(((f.pmic[0x1f98] >> 8) & 0xf) == 0xd);
	CHECK(((f.pmic[0x1f9c] >> 8) & 0xf) == 0x9);
	CHECK((*slot(&f, 0x10006320ULL) & 0x1f) == 0x0d);
	CHECK(*slot(&f, 0x10007018ULL) & (1u << 12));
	CHECK(f.first_pmic < f.first_pin);
	CHECK(f.first_pin < f.first_rgu);
	CHECK(f.first_rgu < f.first_gate);
	CHECK(f.first_gate < f.first_ctrl);
	CHECK(f.first_ctrl < f.first_pericfg);
	mtk6785_wifi_off(&io, &snap);
	for (unsigned r = 0; r < 0x2000; r++) {
		if (f.pmic[r] != ref.pmic[r]) {
			printf("FAIL pmic %#x: %#x != %#x\n", r, f.pmic[r], ref.pmic[r]);
			failures++;
		}
	}
	CHECK(*slot(&f, 0x10005430ULL) == 0xdead1234);
	CHECK(*slot(&f, 0x10005440ULL) == 0xabc00055);
	CHECK(*slot(&f, 0x11ea0000ULL) == 0x12345678);
	CHECK((*slot(&f, 0x10006320ULL) & 0x1f) == 0x12);
	CHECK((f.req0 & 0x46000u) == 0 && (f.req1 & 0x400u) == 0);
	CHECK(f.ack0 == (1u << 18) && f.ack1 == (1u << 10));
	CHECK(*slot(&f, 0x10003438ULL) == 0);
	CHECK(f_read(&f, 0x10007018ULL) == 0);
}

static void
test_patch_path(void)
{
	struct fake f;
	struct mtk6785_wifi_snap snap;
	struct mtk6785_wifi_report rep;
	struct mtk6785_wifi_io io;

	init(&f);
	io = make_io(&f);
	mtk6785_wifi_snapshot(&io, &snap);
	f.patch_ok = true;
	CHECK(mtk6785_wifi_on(&io, f_patch, &f, &rep) == MTK6785_WIFI_OK);
	CHECK(rep.mcu_alive == 0x1d1eu);
	mtk6785_wifi_off(&io, &snap);
	CHECK((f.req0 & 0x46000u) == 0);

	init(&f);
	io = make_io(&f);
	mtk6785_wifi_snapshot(&io, &snap);
	f.patch_ok = false;
	CHECK(mtk6785_wifi_on(&io, f_patch, &f, &rep) == MTK6785_WIFI_PATCH);
	CHECK(*slot(&f, 0x10007018ULL) & (1u << 12));
	mtk6785_wifi_off(&io, &snap);
	CHECK(f_read(&f, 0x10007018ULL) == 0);
}

static void
test_failures(void)
{
	struct fake f;
	struct mtk6785_wifi_snap snap;
	struct mtk6785_wifi_io io;

	init(&f);
	io = make_io(&f);
	mtk6785_wifi_snapshot(&io, &snap);
	f.pmic_fail_read = true;
	CHECK(mtk6785_wifi_on(&io, NULL, NULL, NULL) == MTK6785_WIFI_PMIC);
	CHECK(f.first_ctrl == 0);
	CHECK(f.first_rgu == 0);

	init(&f);
	io = make_io(&f);
	mtk6785_wifi_snapshot(&io, &snap);
	f.never_ack_power = true;
	CHECK(mtk6785_wifi_on(&io, NULL, NULL, NULL) == MTK6785_WIFI_DOMAIN_TIMEOUT);
	CHECK(f.req0 == 0);
	mtk6785_wifi_off(&io, &snap);
	CHECK((*slot(&f, 0x10006320ULL) & 0x1f) == 0x12);
}

int
main(void)
{
	test_cycle_restores();
	test_patch_path();
	test_failures();
	printf(failures ? "FAILED: %d\n" : "all passed\n", failures);
	return failures != 0;
}
