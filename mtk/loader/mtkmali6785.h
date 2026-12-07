/*
 * The GPU of the MT6785 (Helio G95), a Mali-G76 MC4 at 0x13040000, and what has to happen
 * before it answers.
 *
 * A Bifrost Mali needs no firmware, so waking it is power and clocks and nothing else, in the
 * order MediaTek's own kernel does it (clk-mt6785-pg.c, clk-mt6785.c, mtk_gpufreq_core.c):
 *
 *   clock    the "mfg_sel" mux in topckgen, CK_CFG_3: parent 0 is the crystal (26 MHz), and
 *            the mux's gate bit 23 is active low -- writing it to CLK_CFG_3_CLR lets it
 *            through. The crystal is what the block already runs on, so no PLL is programmed;
 *            the faster parents need VGPU at a known OPP, which this probe cannot read
 *   power    six domains in the SPM: MFG_ASYNC (the bridge to the rest of the chip), MFG_TOP
 *            (two SRAM banks), and SHADER0..3 (one bank each). Once MFG_TOP is up the bus
 *            protection between the GPU block and the chip is released in the two steps
 *            MediaTek's kernel takes: step 2 in PROTECTEN, then step 1 in PROTECTEN_1
 *   gate     one clock gate inside the block itself, "BG3D" in mfgcfg at 0x13fbf000
 *
 * after which the GPU's own registers can be read. The DTS's mali node names the same domains
 * (MFG0 = MFG_ASYNC, MFG1 = MFG_TOP, MFG2..5 = SHADER_0..3) and its clocks list is the order
 * they come up in.
 *
 * Sources: Linux drivers/clk/mediatek/clk-mt6785-pg.c (the sequences, word for word),
 * clk-mt6785.c (the mux and the gate), drivers/misc/mediatek/base/power/mt6785/
 * mtk_gpufreq_core.c (the order), mediatek/mt6785.dts (the addresses), and
 * drivers/gpu/drm/panfrost/panfrost_regs.h for the GPU's registers.
 */
#ifndef MTKMALI6785_H
#define MTKMALI6785_H

#include <stdint.h>

/* The two syscon blocks this needs (mt6785.dts: topckgen@10000000, infracfg_ao@10001000).
 * mtkspi.h has the same pair for boards that build the touch path; guard so both can be
 * included in one loader. */
#ifndef INFRACFG_BASE
#define INFRACFG_BASE        0x10001000ULL
#endif
#ifndef TOPCKGEN_BASE
#define TOPCKGEN_BASE        0x10000000ULL
#endif

/* ---- the power controller ---- */

#define SPM_BASE             0x10006000ULL
#define SPM_POWERON_CONFIG   0x000       /* mtk_spm_reg.h POWERON_CONFIG_EN */
#define SPM_POWER_ON_KEY     0x0b160001u /* project code 0xb16 in bits 31:16, BCLK_CG_EN bit 0 */
#define SPM_PWR_STATUS       0x160       /* mtk_spm_reg.h PWR_STATUS (0x180 is a TWAM counter) */
#define SPM_PWR_STATUS_2ND   0x164

#define PWR_RST_B            (1u << 0)
#define PWR_ISO              (1u << 1)
#define PWR_ON               (1u << 2)
#define PWR_ON_2ND           (1u << 3)
#define PWR_CLK_DIS          (1u << 4)
#define PWR_SRAM_PDN         (1u << 8)
#define PWR_SRAM_PDN_ACK     (1u << 12)

struct mali_domain {
	const char *name;
	uint32_t con;           /* its control register in the SPM */
	uint32_t status;        /* its bit in PWR_STATUS and PWR_STATUS_2ND */
	unsigned sram_banks;    /* its SRAM banks, each a PDN bit and an ACK bit apart */
};

/* In the order they come up (mtk_gpufreq_core.c); they go down in the other. */
static const struct mali_domain mali_domains[6] = {
	{ "MFG_ASYNC", 0x328, 1u << 4, 0 },
	{ "MFG_TOP",   0x32c, 1u << 7, 2 },
	{ "SHADER0",   0x330, 1u << 20, 1 },
	{ "SHADER1",   0x334, 1u << 22, 1 },
	{ "SHADER2",   0x338, 1u << 23, 1 },
	{ "SHADER3",   0x350, 1u << 13, 1 },
};

/* The bus protection between the GPU block and the rest of the chip, in infracfg_ao. */
#define INFRA_TOPAXI_PROTECTEN_STA1    0x228
#define INFRA_TOPAXI_PROTECTEN_SET     0x2a0
#define INFRA_TOPAXI_PROTECTEN_CLR     0x2a4
#define INFRA_TOPAXI_PROTECTEN_1_STA1  0x258
#define INFRA_TOPAXI_PROTECTEN_1_SET   0x2a8
#define INFRA_TOPAXI_PROTECTEN_1_CLR   0x2ac
#define MFG_PROT_STEP1       ((1u << 19) | (1u << 20) | (1u << 21))
#define MFG_PROT_STEP2       ((1u << 21) | (1u << 22))

/* ---- the clock (topckgen: clk-mt6785.c's TOP_MUX_MFG) ---- */

#define CLK_CFG_3            0x50
#define CLK_CFG_3_SET        0x54
#define CLK_CFG_3_CLR        0x58
#define CLK_CFG_UPDATE       0x004
#define MFG_SEL_SHIFT        16
#define MFG_SEL_FIELD        (3u << MFG_SEL_SHIFT)
#define MFG_SEL_PDN          (1u << 23)
#define MFG_SEL_CLK26M       0u          /* the crystal the mux already points at after reset */
#define MFG_SEL_MAINPLL_D5   3u          /* 218.4 MHz; only with VGPU >= 612.5 mV (not read here) */
#define MFG_SEL_UPDATE       (1u << 14)

/* ---- the block's own clock gate ---- */

#define MFGCFG_BASE          0x13fbf000ULL
#define MFG_CG_CON           0x000       /* a bit set is a clock held off */
#define MFG_CG_SET           0x004
#define MFG_CG_CLR           0x008
#define MFG_CG_BG3D          (1u << 0)

/* ---- the GPU's own registers ---- */

#define MALI_BASE            0x13040000ULL
#define GPU_ID               0x000
#define GPU_L2_FEATURES      0x004
#define GPU_CORE_FEATURES    0x008
#define GPU_TILER_FEATURES   0x00c
#define GPU_MEM_FEATURES     0x010
#define GPU_MMU_FEATURES     0x014
#define GPU_AS_PRESENT       0x018
#define GPU_JS_PRESENT       0x01c
#define GPU_INT_RAWSTAT      0x020
#define GPU_INT_CLEAR        0x024
#define GPU_INT_MASK         0x028
#define GPU_CMD              0x030
#define GPU_STATUS           0x034
#define GPU_THREAD_MAX       0x0a0
#define GPU_SHADER_PRESENT   0x100
#define GPU_TILER_PRESENT    0x110
#define GPU_L2_PRESENT       0x120
#define GPU_SHADER_READY     0x140
#define GPU_TILER_READY      0x150
#define GPU_L2_READY         0x160
#define GPU_SHADER_PWRON     0x180
#define GPU_TILER_PWRON      0x190
#define GPU_L2_PWRON         0x1a0
#define GPU_SHADER_PWROFF    0x1c0
#define GPU_TILER_PWROFF     0x1d0
#define GPU_L2_PWROFF        0x1e0

#define GPU_CMD_SOFT_RESET   0x01
#define GPU_IRQ_RESET_COMPLETED (1u << 8)

/* ---- waiting, with a limit on it ---- */

/* Until (register & mask) == want, for at most `ms`. 1 if it got there. */
static int mali_wait(uint64_t reg, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t end = dbg_ticks() + dbg_freq() / 1000 * ms;

	do {
		if ((rd32(reg) & mask) == want) {
			return 1;
		}
	} while (dbg_ticks() < end);
	return 0;
}

static void mali_set(uint64_t reg, uint32_t bits)
{
	wr32(reg, rd32(reg) | bits);
}

static void mali_clear(uint64_t reg, uint32_t bits)
{
	wr32(reg, rd32(reg) & ~bits);
}

/* ---- one domain up, or down ---- */

/* Up: power and its second switch, wait, then clock, isolation, reset, and the SRAM banks. */
static int mali_domain_on(const struct mali_domain *d, int *stage)
{
	uint64_t con = SPM_BASE + d->con;

	*stage = 1;
	mali_set(con, PWR_ON);
	mali_set(con, PWR_ON_2ND);
	if (!mali_wait(SPM_BASE + SPM_PWR_STATUS, d->status, d->status, 20) ||
	    !mali_wait(SPM_BASE + SPM_PWR_STATUS_2ND, d->status, d->status, 20)) {
		return 0;
	}
	*stage = 2;
	mali_clear(con, PWR_CLK_DIS);
	mali_clear(con, PWR_ISO);
	mali_set(con, PWR_RST_B);
	for (unsigned bank = 0; bank < d->sram_banks; bank++) {
		uint32_t pdn = PWR_SRAM_PDN << bank, ack = PWR_SRAM_PDN_ACK << bank;

		*stage = 3;
		mali_clear(con, pdn);
		if (!mali_wait(con, ack, 0, 20)) {
			return 0;
		}
	}
	*stage = 0;
	return 1;
}

/* Down, backwards, all the way even when a step does not answer. */
static int mali_domain_off(const struct mali_domain *d)
{
	uint64_t con = SPM_BASE + d->con;
	int answered = 1;

	for (unsigned bank = 0; bank < d->sram_banks; bank++) {
		uint32_t pdn = PWR_SRAM_PDN << bank, ack = PWR_SRAM_PDN_ACK << bank;

		mali_set(con, pdn);
		answered = mali_wait(con, ack, ack, 20) && answered;
	}
	mali_set(con, PWR_ISO);
	mali_set(con, PWR_CLK_DIS);
	mali_clear(con, PWR_RST_B);
	mali_clear(con, PWR_ON);
	mali_clear(con, PWR_ON_2ND);
	return mali_wait(SPM_BASE + SPM_PWR_STATUS, d->status, 0, 20) &&
	    mali_wait(SPM_BASE + SPM_PWR_STATUS_2ND, d->status, 0, 20) && answered;
}

/* The block's side of the bus: step 2, then step 1 (clk-mt6785-pg.c's power-on tail). */
static void mali_bus_open(void)
{
	wr32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_CLR, MFG_PROT_STEP2);
	wr32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_1_CLR, MFG_PROT_STEP1);
	__asm__ volatile("dsb sy");
}

static int mali_bus_close(void)
{
	wr32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_1_SET, MFG_PROT_STEP1);
	if (!mali_wait(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_1_STA1, MFG_PROT_STEP1, MFG_PROT_STEP1, 20)) {
		return 0;
	}
	wr32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_SET, MFG_PROT_STEP2);
	return mali_wait(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_STA1, MFG_PROT_STEP2, MFG_PROT_STEP2, 20);
}

/* What the product number of GPU_ID says, for the ones this phone could plausibly have. */
static const char *mali_name(uint32_t id)
{
	switch (id >> 16) {
	case 0x7212: return "Mali-G52";
	case 0x7402: return "Mali-G52 r1";
	case 0x7211: return "Mali-G76";
	case 0x7093: return "Mali-G31";
	case 0x9093: return "Mali-G57";
	default:     return "an unfamiliar Mali";
	}
}

#endif /* MTKMALI6785_H */
