/*
 * CONNSYS power-on for the MT6785, ported register for register from the loader's
 * connsys_power_on_report() (mtk/loader/mtkconnsys.h:568), which is the order proven on this phone
 * (log run 2026-12-12). Every constant below carries its loader line; the loader in turn cites the
 * vendor functions. Not in this port, on purpose, because the loader does not do them either:
 * POWERON_CONFIG_EN writes, the 0x18002680 clear, and the AFE/ACR/MCU register hooks MT6785 does not have.
 * EMI window and MPU region 27 are stage A, not here.
 */
#include "hakios.mtk6785_connsys_power.h"

/* mtkconnsys.h:219-228 */
#define SPM         0x10006000ULL
#define INFRA       0x10001000ULL
#define RGU         0x10007000ULL
#define PERICFG     0x10003000ULL
#define PCCIF4      0x1024c000ULL
#define PINMUX      0x10005000ULL
#define DRIVING     0x11ea0000ULL
#define MCU         0x18002000ULL
#define MISC_OFF    0x180b1000ULL
#define HIF_ON      0x18007000ULL

/* mtkconnsys.h:231-240, MT6359 */
#define VCN18_CON0     0x1c2a
#define VCN18_OP_EN    0x1c2e
#define VCN18_OP_CFG   0x1c34
#define VCN33_1_MULTI  0x1be8
#define VCN33_1_ANA    0x1f98
#define VCN33_2_CON0   0x1c08
#define VCN33_2_OP_EN  0x1c0c
#define VCN33_2_OP_CFG 0x1c12
#define VCN33_2_MULTI  0x1c18
#define VCN33_2_ANA    0x1f9c

/* mtkconnsys.h:612-640 */
#define IP_VER_OFF     0x10
#define IP_VER_WANT    0x10020600u
#define MCU_ALIVE_OFF  0x600
#define MCU_ALIVE_WANT 0x1d1eu
#define RGU_RESET      0x018
#define RGU_HOLD_BIT   (1u << 12)
#define RGU_KEY        (0x88u << 24)

/* mtkconnsys.h:311-405 */
#define PROT_BANK0     (((1u << 13) | (1u << 14)) | (1u << 18))
#define PROT_BANK1     (1u << 10)

static const uint16_t pmic_regs[MTK6785_WIFI_NPMIC] = {
	VCN18_CON0, VCN18_OP_EN, VCN18_OP_CFG, VCN33_1_MULTI, VCN33_1_ANA,
	VCN33_2_CON0, VCN33_2_OP_EN, VCN33_2_OP_CFG, VCN33_2_MULTI, VCN33_2_ANA,
};

static uint32_t
rd(const struct mtk6785_wifi_io *io, uint64_t pa)
{
	return io->read(io->context, pa);
}

static void
wr(const struct mtk6785_wifi_io *io, uint64_t pa, uint32_t value)
{
	io->write(io->context, pa, value);
}

static void
pause_us(const struct mtk6785_wifi_io *io, unsigned us)
{
	io->delay_us(io->context, us);
}

static void
say(const struct mtk6785_wifi_io *io, const char *what, uint32_t a, uint32_t b)
{
	if (io->log) {
		io->log(io->context, what, a, b);
	}
}

static bool
pm_rmw(const struct mtk6785_wifi_io *io, uint16_t reg, uint16_t clear, uint16_t set)
{
	uint16_t v;

	if (!io->pmic_read(io->context, reg, &v)) {
		return false;
	}
	return io->pmic_write(io->context, reg, (uint16_t)((v & (uint16_t)~clear) | set));
}

/* mtkconnsys.h:277, pmic_ldo_*_lp() */
static bool
ldo_lp(const struct mtk6785_wifi_io *io, uint16_t con0, uint16_t op_en_reg, uint16_t op_cfg_reg,
    unsigned user, bool op_en, bool op_cfg)
{
	uint16_t bit = (uint16_t)(1u << user);
	bool ok = true;

	if (user <= 2) {
		uint16_t mode = (uint16_t)(1u << (user + 10));
		ok &= pm_rmw(io, con0, mode, mode);
	}
	ok &= op_en ? pm_rmw(io, op_en_reg, 0, bit) : pm_rmw(io, op_en_reg, bit, 0);
	if (user != 15) {
		ok &= op_cfg ? pm_rmw(io, op_cfg_reg, 0, bit) : pm_rmw(io, op_cfg_reg, bit, 0);
	}
	return ok;
}

/* mtkconnsys.h:407 */
static bool
vcn18_on(const struct mtk6785_wifi_io *io)
{
	bool ok = true;

	ok &= ldo_lp(io, VCN18_CON0, VCN18_OP_EN, VCN18_OP_CFG, 15, true, false);
	ok &= pm_rmw(io, VCN18_CON0, 0, 1);
	ok &= pm_rmw(io, VCN18_CON0, 1u << 1, 0);
	ok &= ldo_lp(io, VCN18_CON0, VCN18_OP_EN, VCN18_OP_CFG, 0, true, true);
	ok &= pm_rmw(io, VCN33_1_ANA, 0xfu << 8, 0xdu << 8);
	ok &= pm_rmw(io, VCN33_1_MULTI, 0, 1u << 15);
	return ok;
}

/* mtkconnsys.h:419 */
static void
vcn18_off(const struct mtk6785_wifi_io *io)
{
	pm_rmw(io, VCN33_1_MULTI, 1u << 15, 0);
	pause_us(io, 300);
	pm_rmw(io, VCN18_CON0, 1, 0);
}

/* mtkconnsys.h:428 */
static bool
vcn28_on(const struct mtk6785_wifi_io *io)
{
	bool ok = true;

	ok &= ldo_lp(io, VCN33_2_CON0, VCN33_2_OP_EN, VCN33_2_OP_CFG, 15, true, false);
	ok &= ldo_lp(io, VCN33_2_CON0, VCN33_2_OP_EN, VCN33_2_OP_CFG, 15, true, false);
	ok &= pm_rmw(io, VCN33_2_ANA, 0xfu << 8, 9u << 8);
	ok &= pm_rmw(io, VCN33_2_MULTI, 0, 1u << 15);
	ok &= pm_rmw(io, VCN33_2_CON0, 1u << 1, 0);
	ok &= ldo_lp(io, VCN33_2_CON0, VCN33_2_OP_EN, VCN33_2_OP_CFG, 0, true, false);
	return ok;
}

/* mtkconnsys.h:440 */
static void
vcn28_off(const struct mtk6785_wifi_io *io)
{
	ldo_lp(io, VCN33_2_CON0, VCN33_2_OP_EN, VCN33_2_OP_CFG, 0, false, false);
	ldo_lp(io, VCN33_2_CON0, VCN33_2_OP_EN, VCN33_2_OP_CFG, 0, false, false);
	pm_rmw(io, VCN33_2_MULTI, 1u << 15, 0);
}

/* mtkconnsys.h:448 */
static void
pinmux_on(const struct mtk6785_wifi_io *io)
{
	wr(io, PINMUX + 0x430, (rd(io, PINMUX + 0x430) & 0xffffu) | 0x11110000u);
	wr(io, PINMUX + 0x440, (rd(io, PINMUX + 0x440) & 0xfff00000u) | 0x11111u);
	wr(io, DRIVING, rd(io, DRIVING) & 0xff000007u);
}

/* mtkconnsys.h:457 */
static void
pinmux_off(const struct mtk6785_wifi_io *io)
{
	wr(io, PINMUX + 0x430, rd(io, PINMUX + 0x430) & 0xffffu);
	wr(io, PINMUX + 0x440, rd(io, PINMUX + 0x440) & 0xfff00000u);
}

static bool
poll_eq(const struct mtk6785_wifi_io *io, uint64_t pa, uint32_t want, int tries, unsigned delay_ms)
{
	for (int i = 0; i < tries; i++) {
		if (rd(io, pa) == want) {
			return true;
		}
		pause_us(io, delay_ms * 1000u);
	}
	return rd(io, pa) == want;
}

/* mtkconnsys.h:311, spm_mtcmos_ctrl_conn(STA_POWER_ON) */
static bool
domain_on(const struct mtk6785_wifi_io *io)
{
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) | (1u << 2));
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) | (1u << 3));
	for (int i = 0; !((rd(io, SPM + 0x160) & 2u) && (rd(io, SPM + 0x164) & 2u)); i++) {
		if (i >= 10000) {
			return false;
		}
		pause_us(io, 10);
	}
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) & ~(1u << 4));
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) & ~(1u << 1));
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) | (1u << 0));
	wr(io, INFRA + 0x2a4, 1u << 14);
	wr(io, INFRA + 0x2ac, 1u << 10);
	wr(io, INFRA + 0x2a4, (1u << 13) | (1u << 18));
	return true;
}

static bool
wait_ack(const struct mtk6785_wifi_io *io, uint64_t pa, uint32_t mask, uint32_t want)
{
	for (int i = 0; i < 100000; i++) {
		if ((rd(io, pa) & mask) == want) {
			return true;
		}
		pause_us(io, 10);
	}
	return false;
}

/* mtkconnsys.h:351, spm_mtcmos_ctrl_conn(STA_POWER_DOWN); step 1 waits bits 13|18 only */
static void
domain_off(const struct mtk6785_wifi_io *io)
{
	bool s1, s2, s3;

	wr(io, INFRA + 0x2a0, (1u << 13) | (1u << 18));
	s1 = wait_ack(io, INFRA + 0x228, 0x42000u, 0x42000u);
	wr(io, INFRA + 0x2a0, 1u << 14);
	s2 = wait_ack(io, INFRA + 0x228, 0x4000u, 0x4000u);
	wr(io, INFRA + 0x2a8, 1u << 10);
	s3 = wait_ack(io, INFRA + 0x258, 0x400u, 0x400u);
	if (!s1 || !s2 || !s3) {
		say(io, "domain off: protect ack timeout", (s1 ? 1u : 0u) | (s2 ? 2u : 0u) | (s3 ? 4u : 0u),
		    rd(io, INFRA + 0x228));
	}
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) | (1u << 1));
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) | (1u << 4));
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) & ~(1u << 0));
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) & ~(1u << 2));
	wr(io, SPM + 0x320, rd(io, SPM + 0x320) & ~(1u << 3));
	for (int i = 0; i < 10000; i++) {
		if (!(rd(io, SPM + 0x160) & 2u) && !(rd(io, SPM + 0x164) & 2u)) {
			break;
		}
		pause_us(io, 10);
	}
}

void
mtk6785_wifi_snapshot(const struct mtk6785_wifi_io *io, struct mtk6785_wifi_snap *snap)
{
	snap->pmic_valid = 0;
	for (unsigned i = 0; i < MTK6785_WIFI_NPMIC; i++) {
		if (io->pmic_read(io->context, pmic_regs[i], &snap->pmic[i])) {
			snap->pmic_valid |= (uint16_t)(1u << i);
		}
	}
	snap->pin430 = rd(io, PINMUX + 0x430);
	snap->pin440 = rd(io, PINMUX + 0x440);
	snap->drive = rd(io, DRIVING);
	snap->ctrl = rd(io, SPM + 0x320);
	snap->prot0 = rd(io, INFRA + 0x220);
	snap->prot1 = rd(io, INFRA + 0x250);
	snap->pericfg = rd(io, PERICFG + 0x438);
	snap->gate = rd(io, INFRA + 0xc8);
	snap->rgu = rd(io, RGU + RGU_RESET);
}

enum mtk6785_wifi_status
mtk6785_wifi_on(const struct mtk6785_wifi_io *io, mtk6785_wifi_patch_fn patch, void *patch_context,
    struct mtk6785_wifi_report *report)
{
	struct mtk6785_wifi_report none = { 0 };
	bool id_ok;
	bool alive;

	if (!report) {
		report = &none;
	}
	*report = none;
	if (!vcn18_on(io)) {
		return MTK6785_WIFI_PMIC;
	}
	pinmux_on(io);
	pause_us(io, 150);
	if (!vcn28_on(io)) {
		return MTK6785_WIFI_PMIC;
	}
	wr(io, RGU + RGU_RESET, rd(io, RGU + RGU_RESET) | RGU_HOLD_BIT | RGU_KEY);
	wr(io, INFRA + 0xc4, 1u << 28);
	if (!domain_on(io)) {
		return MTK6785_WIFI_DOMAIN_TIMEOUT;
	}
	wr(io, PERICFG + 0x438, rd(io, PERICFG + 0x438) | 1u);
	pause_us(io, 10);
	id_ok = poll_eq(io, MISC_OFF + IP_VER_OFF, IP_VER_WANT, 10, 20);
	report->ip_ver = rd(io, MISC_OFF + IP_VER_OFF);
	report->hw = rd(io, MCU + 0x000);
	report->fw = rd(io, MCU + 0x004);
	report->conf = rd(io, MISC_OFF + 0x1c) & 0xfu;
	report->cpupcr = rd(io, HIF_ON + 0x104);
	if (!id_ok) {
		return MTK6785_WIFI_CHIPID_TIMEOUT;
	}
	if (!patch) {
		return MTK6785_WIFI_OK;
	}
	if (!patch(patch_context, io)) {
		return MTK6785_WIFI_PATCH;
	}
	wr(io, RGU + RGU_RESET, (rd(io, RGU + RGU_RESET) & ~RGU_HOLD_BIT) | RGU_KEY);
	alive = poll_eq(io, MCU + MCU_ALIVE_OFF, MCU_ALIVE_WANT, 25, 20);
	report->mcu_alive = rd(io, MCU + MCU_ALIVE_OFF);
	report->mcu_16c = rd(io, MCU + 0x16c);
	report->cpupcr = rd(io, HIF_ON + 0x104);
	return alive ? MTK6785_WIFI_OK : MTK6785_WIFI_MCU_TIMEOUT;
}

/* mtkconnsys.h:644-690, vendor power-off then the loader's restore of the pre-test state */
void
mtk6785_wifi_off(const struct mtk6785_wifi_io *io, const struct mtk6785_wifi_snap *snap)
{
	wr(io, PERICFG + 0x438, 0);
	domain_off(io);
	pause_us(io, 100);
	wr(io, PCCIF4 + 0x14, 0xff);
	wr(io, INFRA + 0xc0, 1u << 28);
	vcn28_off(io);
	pinmux_off(io);
	vcn18_off(io);
	say(io, "vendor off done: spm", rd(io, SPM + 0x160), rd(io, SPM + 0x164));

	for (unsigned i = 0; i < MTK6785_WIFI_NPMIC; i++) {
		if (snap->pmic_valid & (1u << i)) {
			io->pmic_write(io->context, pmic_regs[i], snap->pmic[i]);
		}
	}
	wr(io, PINMUX + 0x430, snap->pin430);
	wr(io, PINMUX + 0x440, snap->pin440);
	wr(io, DRIVING, snap->drive);
	wr(io, SPM + 0x320, (rd(io, SPM + 0x320) & ~0x1fu) | (snap->ctrl & 0x1fu));
	if (snap->prot0 & PROT_BANK0) {
		wr(io, INFRA + 0x2a0, snap->prot0 & PROT_BANK0);
	}
	wr(io, INFRA + 0x2a4, (~snap->prot0) & PROT_BANK0);
	if (snap->prot1 & PROT_BANK1) {
		wr(io, INFRA + 0x2a8, snap->prot1 & PROT_BANK1);
	}
	wr(io, INFRA + 0x2ac, (~snap->prot1) & PROT_BANK1);
	wr(io, PERICFG + 0x438, snap->pericfg);
	if (snap->gate & (1u << 28)) {
		wr(io, INFRA + 0xc0, 1u << 28);
	} else {
		wr(io, INFRA + 0xc4, 1u << 28);
	}
	wr(io, RGU + RGU_RESET, (snap->rgu & 0x00ffffffu) | RGU_KEY);
	say(io, "restored: spm", rd(io, SPM + 0x160), rd(io, SPM + 0x164));
	say(io, "restored: ctrl, rgu", rd(io, SPM + 0x320), rd(io, RGU + RGU_RESET));
}
