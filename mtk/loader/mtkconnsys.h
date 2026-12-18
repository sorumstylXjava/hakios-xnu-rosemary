/*
 * What Android's device tree says about CONNSYS, the Wi-Fi/Bluetooth/GPS subsystem of the MT6768
 * (with the MT6631 radio): step 1 of docs/wifi-x6826b.md, reading only. MediaTek's driver
 * (common_main/platform/mt6768.c in MiCode/MTK_kernel_modules merlin-r-oss) takes the addresses of
 * every block it touches from its node's "reg" by index (the MCU config, TOP RGU, INFRACFG_AO, SPM,
 * the MCU's misc and HIF blocks ...), its interrupt from "interrupts", and the memory the firmware
 * runs from from a reserved-memory node; none of that is a constant of the source. LK hands us the
 * very tree Android boots with, so the values are printed from it here, before XNU starts.
 *
 * Every node whose name or "compatible" says consys, conninfra, connsys, wifi, wlan or gps is
 * printed: its name, its compatible strings, and its "reg" and "interrupts" as the raw 32-bit
 * words they are (the parent's #address-cells and #size-cells are printed too, so nothing about
 * them is assumed here).
 */

/*
 * CONNSYS_AP_DUMP: print the AP-side power switch and bus protection of CONNSYS, read-only, on the
 * loader's screen before anything else runs. Same registers as the XNU diagnostic (SPM 0x10006000
 * 0x160/0x164/0x320, INFRACFG 0x10001000 0x220/0x228/0x250/0x258, TOPRGU 0x10007000 0x018), so a
 * run that never reaches XNU still shows whether bits 13, 14, 18 (bank 0) and 10 (bank 1) are
 * requested and acknowledged. No write, no radio MMIO.
 */
#ifndef CONNSYS_AP_DUMP
#define CONNSYS_AP_DUMP  0
#endif

#if CONNSYS_AP_DUMP
static void
connsys_ap_report(void)
{
	const uint64_t spm = 0x10006000ULL, infra = 0x10001000ULL, rgu = 0x10007000ULL;
	uint32_t cfg = rd32(spm + 0x000), s0 = rd32(spm + 0x160), s1 = rd32(spm + 0x164);
	uint32_t ctrl = rd32(spm + 0x320);
	uint32_t req = rd32(infra + 0x220), ack = rd32(infra + 0x228);
	uint32_t req2 = rd32(infra + 0x250), ack2 = rd32(infra + 0x258);
	uint32_t rst = rd32(rgu + 0x018);

	fbc.scale = 2;
	out("CONNSYS AP, read-only\n");
	out("SPM cfg "); out_hex(cfg); out(" status "); out_hex(s0);
	out(" / "); out_hex(s1); out(" ctrl "); out_hex(ctrl); out("\n");
	out("protect bits 13|14|18: req "); out_hex(req & 0x46000u);
	out(" ack "); out_hex(ack & 0x46000u); out("\n");
	out("protect bit 10: req "); out_hex(req2 & 0x400u);
	out(" ack "); out_hex(ack2 & 0x400u); out("\n");
	out("raw "); out_hex(req); out(" "); out_hex(ack);
	out(" | "); out_hex(req2); out(" "); out_hex(ack2); out("\n");
	out("MCU reset "); out_hex(rst);
	out((rst & (1u << 12)) ? " held\n" : " released\n");
	fbc.scale = 1;
}
#endif

/*
 * CONNSYS_AP_CYCLE: run the kernel's guarded isolated AP switch round trip (the same code the
 * kernel builds, mtk/mt6785/drivers/wifi/hakios.mtk6785_connsys_ap.c) before XNU starts, print
 * its stages on the loader's screen and park. Reset stays asserted, isolation and clock gating
 * stay on, bus protection is established and never released, and a failed acknowledgement stops
 * the run before any power request. Read-only apart from those AP-side registers.
 * Build it with -DCONNSYS_AP_CYCLE=1 -Idrivers/core (the included .c needs the kernel's header).
 */
#ifndef CONNSYS_AP_CYCLE
#define CONNSYS_AP_CYCLE 0
#endif

#if CONNSYS_AP_CYCLE
#include "../../mtk/mt6785/drivers/wifi/hakios.mtk6785_connsys_ap.c"

static uint32_t
connsys_rd(void *context, enum mtk6785_conn_block block, unsigned offset)
{
	(void)context;
	uint64_t base = block == MTK6785_CONN_SPM ? 0x10006000ULL :
	    block == MTK6785_CONN_INFRA ? 0x10001000ULL : 0x10007000ULL;
	return rd32(base + offset);
}

static void
connsys_wr(void *context, enum mtk6785_conn_block block, unsigned offset, uint32_t value)
{
	(void)context;
	uint64_t base = block == MTK6785_CONN_SPM ? 0x10006000ULL :
	    block == MTK6785_CONN_INFRA ? 0x10001000ULL : 0x10007000ULL;

	wr32(base + offset, value);
	__asm__ volatile("dsb sy" ::: "memory");
}

/* The cycle polls every 10 us; the system counter runs at CNTFRQ (13 MHz on this phone). */
static void
connsys_delay(void *context, unsigned us)
{
	(void)context;
	uint64_t freq, start, ticks, now;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
	ticks = (freq / 1000000u) * us;
	do {
		__asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
	} while (now - start < ticks);
}

static const char *
connsys_stage_text(enum mtk6785_conn_stage stage)
{
	switch (stage) {
	case MTK6785_CONN_OK: return "ok";
	case MTK6785_CONN_NOT_COLD: return "not cold and isolated";
	case MTK6785_CONN_UNPROTECTED: return "bus protection not confirmed";
	case MTK6785_CONN_SPM_DISABLED: return "SPM BCLK_CG_EN clear";
	case MTK6785_CONN_RESET_ASSERT: return "could not hold MCU reset";
	case MTK6785_CONN_HOLD_LOST: return "isolation or MCU reset lost";
	case MTK6785_CONN_ON_TIMEOUT: return "power-on not acknowledged";
	case MTK6785_CONN_OFF_TIMEOUT: return "power-off not confirmed";
	case MTK6785_CONN_RESET_RESTORE: return "could not restore MCU reset";
	}
	return "unknown";
}

static void
connsys_ap_cycle_report(void)
{
	const struct mtk6785_conn_io io = { 0, connsys_rd, connsys_wr, connsys_delay };
	struct mtk6785_conn_result r = mtk6785_conn_ap_cycle(&io);

	fbc.scale = 2;
	out("CYCLE test: "); out(connsys_stage_text(r.test)); out("\n");
	out("CYCLE cleanup: "); out(connsys_stage_text(r.cleanup)); out("\n");
	fbc.scale = 1;
}
#endif

/*
 * CONNSYS_EMI_SETUP: take the top 4 MiB of the XNU window for the CONNSYS firmware, zero it and
 * point the AP's EMI remap at it (INFRACFG_AO 0x10001380 = PA >> 16, 0x10001388 = 0x1000), the two
 * writes consys_emi_set_remapping_reg() makes on the vendor kernel. The window it takes is
 * 0xff000000..0xff3fffff, 16 MiB aligned and below the reserved hole at 0xffd00000; BOARD_XNU_MEM_SIZE
 * has to end there (0x3f000000) for XNU not to hand the same 4 MiB to its allocator. Read-only for
 * the radio: CONN is cold, isolated and unprotected when this runs.
 */
#ifndef CONNSYS_EMI_SETUP
#define CONNSYS_EMI_SETUP 0
#endif

#if CONNSYS_EMI_SETUP
#define CONNSYS_EMI_PA      0xff000000ULL
#define CONNSYS_EMI_SIZE    0x400000u
#define CONNSYS_EMI_INFRA   0x10001000ULL

static void
connsys_emi_setup(void)
{
	volatile uint32_t *window = (volatile uint32_t *)CONNSYS_EMI_PA;
	uint32_t dirty = 0;

	for (unsigned i = 0; i < CONNSYS_EMI_SIZE / 4; i++) {
		if (window[i] != 0) {
			dirty++;
		}
		window[i] = 0;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	wr32(CONNSYS_EMI_INFRA + 0x380, (uint32_t)((CONNSYS_EMI_PA >> 16) & 0xfffffu));
	wr32(CONNSYS_EMI_INFRA + 0x388, (uint32_t)((0x10003000u >> 16) & 0xfffffu));
	__asm__ volatile("dsb sy" ::: "memory");

	fbc.scale = 2;
	out("EMI window "); out_hex(CONNSYS_EMI_PA); out(" + "); out_hex(CONNSYS_EMI_SIZE);
	out(", "); out_dec(dirty); out(" words were not zero\n");
	out("EMI remap "); out_hex(rd32(CONNSYS_EMI_INFRA + 0x380));
	out(" / "); out_hex(rd32(CONNSYS_EMI_INFRA + 0x388)); out("\n");
	fbc.scale = 1;
}
#endif

/*
 * CONNSYS_POWER_ON: bring CONNSYS up the way Android's vendor driver does on MT6785
 * (mtk_wcn_consys_hw_reg_ctrl in mtk_wcn_consys_hw.c, ops in platform/mt6785.c), read the
 * chip IDs the vendor polls for, then run the vendor power-off and restore every register
 * this touched to the value it had before the test. Prints every stage and parks, so the
 * result can be photographed; nothing is left powered.
 *
 * MT6785 specifics, all from the lineage-23.0 tree:
 *  - consys_co_clock_type() returns 0, so reg_ctrl(1, 0) takes the NOT-co-clock branch:
 *    vcn28_hw_mode_ctrl(ENABLE) + hw_vcn28_ctrl(ENABLE) (the VCN33_2 rail), no XO_WCN/DCXO
 *    clock-buffer step, and efuse_paldo_ctrl is a no-op for co_clock_type 0.
 *  - CONSYS_PWR_ON_OFF_API_AVAILABLE=1: hw_power_ctrl is clk_prepare_enable(ccif4_ap) +
 *    clk_prepare_enable(scp_conn_main) + CON_PWR_ON bit 0. The domain enable underneath is
 *    spm_mtcmos_ctrl_conn() in clk-mt6785-pg.c (SPM PWR_ON/PWR_ON_2ND, status wait,
 *    CLK_DIS/ISO clear, RST_B set, bus-protection release), replicated register for register.
 *  - consys_hw_vcn18_ctrl also enables the VCN33_1 Wi-Fi rail (regulator "vcn33_1_wifi",
 *    3.3 V); on power-off it disables VCN33_1, waits 300 us, then disables VCN18.
 *  - AFE/ACR register settings are empty stubs on MT6785 and the ROM-patch download is a
 *    firmware step for later; neither is needed to read the chip IDs, so both are skipped.
 *    The other reg_ctrl hooks between chip-ID poll and reset release (access-EMI-hw-mode,
 *    EMI entry address, XO osc ctrl, ADIE identify, Wi-Fi ctrl setting, bus timeout, MCU
 *    mem-pdn delay, ROM desel, polling-goto-idle) are absent from MT6785's ops table, so
 *    the vendor driver skips them too (mt6785.c consys_ic_ops_mt6785); verified 2026-12-12.
 *    The one probe-time step MT6785 does run and this test now also runs is EMI MPU
 *    region 27 (cp_emi_mpu_region27 below), which the first run omitted.
 */
#ifndef CONNSYS_POWER_ON
#define CONNSYS_POWER_ON 0
#endif

/*
 * CONNSYS_PARK: the AP-dump/AP-cycle and power-on reports normally stop in the loader so
 * the screen can be photographed, and then no watcher runs. Build with
 * -DCONNSYS_PARK=0 to go on into XNU instead; the watcher then saves the log to pstore.
 * The loader's own report lines are copied into a small keep buffer around the report and
 * written ahead of the kernel log in every snapshot (keep_buf in mtkloader.c).
 */
#ifndef CONNSYS_PARK
#define CONNSYS_PARK 1
#endif

#if CONNSYS_POWER_ON
#define CP_SPM        0x10006000ULL
#define CP_INFRA      0x10001000ULL
#define CP_RGU        0x10007000ULL
#define CP_PERICFG    0x10003000ULL
#define CP_PCCIF4     0x1024c000ULL
#define CP_PINMUX     0x10005000ULL
#define CP_DRIVING    0x11ea0000ULL
#define CP_MCU        0x18002000ULL
#define CP_MISC_OFF   0x180b1000ULL
#define CP_HIF_ON     0x18007000ULL

/* MT6359 PMIC registers (include/linux/mfd/mt6359/registers.h) */
#define CP_VCN18_CON0   0x1c2a    /* bit0 EN, bit1 LP, bit10 SRCLKEN0 op-mode */
#define CP_VCN18_OP_EN  0x1c2e    /* bit = user: SRCLKEN0=0, SW=15 */
#define CP_VCN18_OP_CFG 0x1c34
#define CP_VCN33_1_MULTI 0x1be8   /* bit15: VCN33_1 EN_1 (Wi-Fi) */
#define CP_VCN33_1_ANA  0x1f98    /* bits11:8 VOSEL: 13 = 3.3 V */
#define CP_VCN33_2_CON0 0x1c08    /* bit0 EN_0, bit1 LP, bit10 SRCLKEN0 op-mode */
#define CP_VCN33_2_OP_EN 0x1c0c
#define CP_VCN33_2_OP_CFG 0x1c12
#define CP_VCN33_2_MULTI 0x1c18   /* bit15: VCN33_2 EN_1 (Wi-Fi) */
#define CP_VCN33_2_ANA  0x1f9c    /* bits11:8 VOSEL: 9 = 2.8 V */

static uint16_t
cp_pmic_rd(uint32_t reg)
{
	uint16_t v = 0;

	if (!pwrap_read(reg, &v)) {
		out("pmic rd fail "); out_hex(reg); out("\n");
		return 0xffff;
	}
	return v;
}

static void
cp_pmic_wr(uint32_t reg, uint16_t value)
{
	if (!pwrap_write(reg, value)) {
		out("pmic wr fail "); out_hex(reg); out("\n");
	}
}

/* clear `clear_bits`, then set `set_bits`, in one 16-bit PMIC register */
static void
cp_pmic_rmw(uint32_t reg, uint16_t clear_bits, uint16_t set_bits)
{
	uint16_t v = cp_pmic_rd(reg);

	if (v == 0xffff) {
		return;
	}
	cp_pmic_wr(reg, (uint16_t)((v & (uint16_t)~clear_bits) | set_bits));
}

/* pmic_ldo_*_lp(): op-mode=1 into CON0 bit (user+10) for SRCLKEN users, the user's
 * OP_EN bit, and (except for the SW user) the user's OP_CFG bit. */
static void
cp_ldo_lp(uint32_t con0, uint32_t op_en_reg, uint32_t op_cfg_reg, unsigned user,
    unsigned op_en, unsigned op_cfg)
{
	if (user <= 2) {
		cp_pmic_rmw(con0, (uint16_t)(1u << (user + 10)), (uint16_t)(1u << (user + 10)));
	}
	if (op_en) {
		cp_pmic_rmw(op_en_reg, 0, (uint16_t)(1u << user));
	} else {
		cp_pmic_rmw(op_en_reg, (uint16_t)(1u << user), 0);
	}
	if (user != 15) {
		if (op_cfg) {
			cp_pmic_rmw(op_cfg_reg, 0, (uint16_t)(1u << user));
		} else {
			cp_pmic_rmw(op_cfg_reg, (uint16_t)(1u << user), 0);
		}
	}
}

static int                 /* 1 when the register reads the wanted value within the tries */
cp_poll_eq(uint64_t addr, uint32_t want, int tries, uint32_t delay_ms)
{
	for (int i = 0; i < tries; i++) {
		if (rd32(addr) == want) {
			return 1;
		}
		dbg_delay_ms(delay_ms);
	}
	return rd32(addr) == want;
}

/* spm_mtcmos_ctrl_conn(STA_POWER_ON), clk-mt6785-pg.c. Returns 0 on status timeout. */
static int
cp_domain_on(void)
{
	uint32_t v;

	v = rd32(CP_SPM + 0x320) | (1u << 2);          /* PWR_ON */
	wr32(CP_SPM + 0x320, v);
	__asm__ volatile("dsb sy" ::: "memory");
	v = rd32(CP_SPM + 0x320) | (1u << 3);          /* PWR_ON_2ND */
	wr32(CP_SPM + 0x320, v);
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 10000; i++) {
		if ((rd32(CP_SPM + 0x160) & 2u) && (rd32(CP_SPM + 0x164) & 2u)) {
			break;
		}
		dbg_delay_us(10);
		if (i == 9999) {
			out("domain on: status timeout\n");
			return 0;
		}
	}
	v = rd32(CP_SPM + 0x320) & ~(1u << 4);         /* PWR_CLK_DIS = 0 */
	wr32(CP_SPM + 0x320, v);
	v = rd32(CP_SPM + 0x320) & ~(1u << 1);         /* PWR_ISO = 0 */
	wr32(CP_SPM + 0x320, v);
	v = rd32(CP_SPM + 0x320) | (1u << 0);          /* PWR_RST_B = 1 */
	wr32(CP_SPM + 0x320, v);
	__asm__ volatile("dsb sy" ::: "memory");
	wr32(CP_INFRA + 0x2a4, 1u << 14);              /* release step2 */
	wr32(CP_INFRA + 0x2ac, 1u << 10);              /* release step2_1 */
	wr32(CP_INFRA + 0x2a4, (1u << 13) | (1u << 18)); /* release step1 */
	__asm__ volatile("dsb sy" ::: "memory");
	return 1;
}

/* spm_mtcmos_ctrl_conn(STA_POWER_DOWN), clk-mt6785-pg.c. The vendor spins without a
 * bound; here each step waits up to 1 s (100000 x 10 us) so a stuck ack cannot hang the
 * loader, and a timeout prints the raw ack registers. Step 1 waits only bits 13|18
 * (CONN_PROT_STEP1_0_ACK_MASK); bit 14 belongs to step 2, so waiting for 0x46000 here
 * could never succeed before step 2 is requested. */
static void
cp_domain_off(void)
{
	uint32_t v;
	int to1 = 0, to2 = 0, to3 = 0;

	wr32(CP_INFRA + 0x2a0, (1u << 13) | (1u << 18));   /* step1 */
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 100000 && !to1; i++) {
		to1 = (rd32(CP_INFRA + 0x228) & 0x42000u) == 0x42000u;
		if (!to1) {
			dbg_delay_us(10);
		}
	}
	wr32(CP_INFRA + 0x2a0, 1u << 14);                 /* step2 */
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 100000 && !to2; i++) {
		to2 = (rd32(CP_INFRA + 0x228) & 0x4000u) != 0;
		if (!to2) {
			dbg_delay_us(10);
		}
	}
	wr32(CP_INFRA + 0x2a8, 1u << 10);                 /* step2_1 */
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 100000 && !to3; i++) {
		to3 = (rd32(CP_INFRA + 0x258) & 0x400u) != 0;
		if (!to3) {
			dbg_delay_us(10);
		}
	}
	if (!to1 || !to2 || !to3) {
		out("domain off: protect ack timeout step1=");
		out_dec(to1); out(" step2="); out_dec(to2); out(" step2_1="); out_dec(to3);
		out(" ack228="); out_hex(rd32(CP_INFRA + 0x228));
		out(" ack258="); out_hex(rd32(CP_INFRA + 0x258)); out("\n");
	}
	v = rd32(CP_SPM + 0x320) | (1u << 1);          /* PWR_ISO = 1 */
	wr32(CP_SPM + 0x320, v);
	v = rd32(CP_SPM + 0x320) | (1u << 4);          /* PWR_CLK_DIS = 1 */
	wr32(CP_SPM + 0x320, v);
	v = rd32(CP_SPM + 0x320) & ~(1u << 0);         /* PWR_RST_B = 0 */
	wr32(CP_SPM + 0x320, v);
	v = rd32(CP_SPM + 0x320) & ~(1u << 2);         /* PWR_ON = 0 */
	wr32(CP_SPM + 0x320, v);
	v = rd32(CP_SPM + 0x320) & ~(1u << 3);         /* PWR_ON_2ND = 0 */
	wr32(CP_SPM + 0x320, v);
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 10000; i++) {
		if (!(rd32(CP_SPM + 0x160) & 2u) && !(rd32(CP_SPM + 0x164) & 2u)) {
			break;
		}
		dbg_delay_us(10);
	}
}

/* consys_hw_vcn18_ctrl(ENABLE): VCN18 on, then the VCN33_1 Wi-Fi rail at 3.3 V. */
static void
cp_vcn18_on(void)
{
	cp_ldo_lp(CP_VCN18_CON0, CP_VCN18_OP_EN, CP_VCN18_OP_CFG, 15, 1, 0); /* SW_OP_EN */
	cp_pmic_rmw(CP_VCN18_CON0, 0, 1);                                    /* regulator_enable */
	cp_pmic_rmw(CP_VCN18_CON0, 1u << 1, 0);                              /* SW_LP = 0 */
	cp_ldo_lp(CP_VCN18_CON0, CP_VCN18_OP_EN, CP_VCN18_OP_CFG, 0, 1, 1);  /* SRCLKEN0, HW_LP */
	cp_pmic_rmw(CP_VCN33_1_ANA, 0xfu << 8, 0xdu << 8);                   /* 3.3 V */
	cp_pmic_rmw(CP_VCN33_1_MULTI, 0, 1u << 15);                          /* EN_1 on */
}

/* consys_hw_vcn18_ctrl(DISABLE) */
static void
cp_vcn18_off(void)
{
	cp_pmic_rmw(CP_VCN33_1_MULTI, 1u << 15, 0);
	dbg_delay_us(300);
	cp_pmic_rmw(CP_VCN18_CON0, 1, 0);
}

/* the not-co-clock branch of reg_ctrl(1): hw_mode enable, then hw_vcn28_ctrl(ENABLE) */
static void
cp_vcn28_on(void)
{
	cp_ldo_lp(CP_VCN33_2_CON0, CP_VCN33_2_OP_EN, CP_VCN33_2_OP_CFG, 15, 1, 0); /* hw_mode */
	cp_ldo_lp(CP_VCN33_2_CON0, CP_VCN33_2_OP_EN, CP_VCN33_2_OP_CFG, 15, 1, 0);
	cp_pmic_rmw(CP_VCN33_2_ANA, 0xfu << 8, 9u << 8);                           /* 2.8 V */
	cp_pmic_rmw(CP_VCN33_2_MULTI, 0, 1u << 15);
	cp_pmic_rmw(CP_VCN33_2_CON0, 1u << 1, 0);                                  /* SW_LP = 0 */
	cp_ldo_lp(CP_VCN33_2_CON0, CP_VCN33_2_OP_EN, CP_VCN33_2_OP_CFG, 0, 1, 0);  /* SRCLKEN0, HW_OFF */
}

/* the co_clock_type == 0 branch of reg_ctrl(0) */
static void
cp_vcn28_off(void)
{
	cp_ldo_lp(CP_VCN33_2_CON0, CP_VCN33_2_OP_EN, CP_VCN33_2_OP_CFG, 0, 0, 0);  /* hw_mode off */
	cp_ldo_lp(CP_VCN33_2_CON0, CP_VCN33_2_OP_EN, CP_VCN33_2_OP_CFG, 0, 0, 0);
	cp_pmic_rmw(CP_VCN33_2_MULTI, 1u << 15, 0);
}

static void
cp_pinmux_on(void)
{
	wr32(CP_PINMUX + 0x430, (rd32(CP_PINMUX + 0x430) & 0xffffu) | 0x11110000u);
	wr32(CP_PINMUX + 0x440, (rd32(CP_PINMUX + 0x440) & 0xfff00000u) | 0x11111u);
	wr32(CP_DRIVING, rd32(CP_DRIVING) & 0xff000007u);
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
cp_pinmux_off(void)
{
	wr32(CP_PINMUX + 0x430, rd32(CP_PINMUX + 0x430) & 0xffffu);
	wr32(CP_PINMUX + 0x440, rd32(CP_PINMUX + 0x440) & 0xfff00000u);
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * EMI MPU region 27 for the EMI window: consys_emi_mpu_set_region_protection() +
 * emi_mpu_set_protection() on MT6785 (drivers/misc/mediatek/emi/submodule/mpu_v1.c,
 * emi_mpu_smc_protect -> MTK_SIP_KERNEL_EMIMPU_SET 0x82000262|0x40000000 with
 * start = (PA >> 16) | region<<24, end = (end >> 16) | dgroup<<24; MT6785:
 * EMI_MPU_DOMAIN_NUM 16, EMI_MPU_ALIGN_BITS 16, region 27). APC per domain d0..d15 from
 * the vendor SET_ACCESS_PERMISSION(..., LOCK, F,F,F,F,F,F,F, F,F,F,F,F,F, NP,F,NP)
 * (mpu_v1.h, dgroup 2): d0=NO_PROTECTION, d1=FORBIDDEN, d2=NO_PROTECTION, d3..d15=
 * FORBIDDEN. The vendor calls this at probe time, before the first reg_ctrl(1); without
 * it the MCU's EMI accesses to our window at 0xff000000 may be forbidden. Region 27 is
 * LOCKed once set, exactly as the vendor sets it. Returns TF-A's x0 for each dgroup.
 */
#ifndef CONNSYS_EMI_PA
#define CONNSYS_EMI_PA  0xff000000ULL
#endif
#ifndef CONNSYS_EMI_SIZE
#define CONNSYS_EMI_SIZE  0x400000u
#endif

static uint64_t
cp_smc_emimpu_set(uint32_t start, uint32_t end, uint32_t apc)
{
	register uint64_t x0 __asm__("x0") = 0x82000262ULL | 0x40000000ULL;
	register uint64_t x1 __asm__("x1") = start;
	register uint64_t x2 __asm__("x2") = end;
	register uint64_t x3 __asm__("x3") = apc;

	__asm__ volatile("smc #0"
	    : "+r"(x0)
	    : "r"(x1), "r"(x2), "r"(x3)
	    : "x4", "x5", "x6", "x7", "memory");
	return x0;
}

static void
cp_emi_mpu_region27(void)
{
	static const uint32_t d[16] = { 0, 5, 0, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5 };
	uint32_t apc[2] = { 0, 0 };
	uint32_t start = (uint32_t)(CONNSYS_EMI_PA >> 16) | (27u << 24);
	uint32_t endbase = (uint32_t)((CONNSYS_EMI_PA + CONNSYS_EMI_SIZE - 1) >> 16);

	for (int j = 0; j < 8; j++) {
		apc[0] |= (d[j] & 7u) << (3 * j);
		apc[1] |= (d[8 + j] & 7u) << (3 * j);
	}
	apc[0] |= 0x80000000u;                            /* LOCK, group 0 only */
	out("emi mpu region27:");
	for (int i = 1; i >= 0; i--) {
		uint64_t r = cp_smc_emimpu_set(start, endbase | ((uint32_t)i << 24), apc[i]);

		out(" smc="); out_hex((uint32_t)r);
	}
	out("\n");
}

/*
 * CONNSYS_ROMPATCH: after the IP_VER poll matches, the vendor downloads the ROM patches
 * into EMI (consys_dl_rom_patch in polling_consys_chipid -> mtk_wcn_soc_rom_patch_dwn:
 * body = file minus the 48-byte wmt_rom_patch header, copied to emi_ap_phy_addr +
 * EmiOffset). Measured on this phone's Android (dmesg, 2026-12-12): MCU patch
 * soc1_0_ram_mcu_2a_1_hdr.bin at offset 0x0, BT at 0x80000, Wi-Fi at 0x140000; the MCU
 * one is the only one that fits the loader's slot before the Android Image at 0x40000,
 * and the one the MCU needs to reach idle (0x18002600 == 0x1D1E). The file is incbin'ed
 * from the phone's own /vendor/firmware (pulled read-only to /tmp/opencode/connsysfw/,
 * sha256 ec2e3c12...; not committed, it is a vendor blob). BT/Wi-Fi patches are a
 * later, XNU-side step.
 */
#ifndef CONNSYS_ROMPATCH
#define CONNSYS_ROMPATCH 0
#endif

#if CONNSYS_ROMPATCH
__asm__(".section .rodata\n"
    ".global cp_rompatch_mcu_start\n"
    "cp_rompatch_mcu_start:\n"
    ".incbin \"/tmp/opencode/connsysfw/soc1_0_ram_mcu_2a_1_hdr.bin\"\n"
    ".global cp_rompatch_mcu_end\n"
    "cp_rompatch_mcu_end:\n"
    ".previous\n");
extern const unsigned char cp_rompatch_mcu_start[], cp_rompatch_mcu_end[];

static void
cp_rompatch_mcu(void)
{
	volatile unsigned char *emi = (volatile unsigned char *)(uintptr_t)CONNSYS_EMI_PA;
	const unsigned file_size = (unsigned)(cp_rompatch_mcu_end - cp_rompatch_mcu_start);
	const unsigned body = file_size > 48 ? file_size - 48 : 0;

	if (body == 0 || body > CONNSYS_EMI_SIZE) {
		out("rompatch mcu: bad size "); out_hex(file_size); out("\n");
		return;
	}
	for (unsigned i = 0; i < body; i++) {
		emi[i] = cp_rompatch_mcu_start[48 + i];
	}
	__asm__ volatile("dsb sy" ::: "memory");
	out("rompatch mcu: hdr hw "); out_hex(*(const uint16_t *)(cp_rompatch_mcu_start + 20));
	out(" sw "); out_hex(*(const uint16_t *)(cp_rompatch_mcu_start + 22));
	out(", body "); out_hex(body); out(" -> EMI+0\n");
}
#endif

static void
connsys_power_on_report(void)
{
	plog_reset();           /* this run's lines only, so pstore holds exactly the report */
	plog_flush();
	/* the pre-test state, restored at the end, whatever happened in between */
	uint16_t s_v18_con0 = cp_pmic_rd(CP_VCN18_CON0), s_v18_en = cp_pmic_rd(CP_VCN18_OP_EN);
	uint16_t s_v18_cfg = cp_pmic_rd(CP_VCN18_OP_CFG), s_v331_m = cp_pmic_rd(CP_VCN33_1_MULTI);
	uint16_t s_v331_a = cp_pmic_rd(CP_VCN33_1_ANA);
	uint16_t s_v332_con0 = cp_pmic_rd(CP_VCN33_2_CON0), s_v332_en = cp_pmic_rd(CP_VCN33_2_OP_EN);
	uint16_t s_v332_cfg = cp_pmic_rd(CP_VCN33_2_OP_CFG), s_v332_m = cp_pmic_rd(CP_VCN33_2_MULTI);
	uint16_t s_v332_a = cp_pmic_rd(CP_VCN33_2_ANA);
	uint32_t s_pin430 = rd32(CP_PINMUX + 0x430), s_pin440 = rd32(CP_PINMUX + 0x440);
	uint32_t s_drive = rd32(CP_DRIVING), s_ctrl = rd32(CP_SPM + 0x320);
	uint32_t s_prot0 = rd32(CP_INFRA + 0x220), s_prot1 = rd32(CP_INFRA + 0x250);
	uint32_t s_ccu = rd32(CP_PERICFG + 0x438), s_gate = rd32(CP_INFRA + 0xc8);
	uint32_t s_rgu = rd32(CP_RGU + 0x018);
	uint32_t id = 0, alive = 0;
	int domain_ok, id_ok;

	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.scale = 2;
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	out("CONNSYS power-on test (vendor order, MT6785)\n");
	out("before: spm "); out_hex(rd32(CP_SPM + 0x160)); out("/");
	out_hex(rd32(CP_SPM + 0x164)); out(" ctrl "); out_hex(s_ctrl);
	out(" rgu "); out_hex(s_rgu); out("\n");
	out("vcn18 "); out_hex(s_v18_con0); out("/"); out_hex(s_v18_en); out("/");
	out_hex(s_v18_cfg); out(" v331m "); out_hex(s_v331_m);
	out(" v332 "); out_hex(s_v332_con0); out("/"); out_hex(s_v332_en); out("/");
	out_hex(s_v332_cfg); out("/"); out_hex(s_v332_m); out("\n");

	cp_emi_mpu_region27();    /* vendor sets this at probe, before the first power-on */
	cp_vcn18_on();
	out("vcn18+vcn33_1 on: con0 "); out_hex(cp_pmic_rd(CP_VCN18_CON0));
	out(" multi1 "); out_hex(cp_pmic_rd(CP_VCN33_1_MULTI)); out("\n");
	cp_pinmux_on();
	dbg_delay_us(150);
	cp_vcn28_on();
	out("vcn33_2 on: con0 "); out_hex(cp_pmic_rd(CP_VCN33_2_CON0));
	out(" multi2 "); out_hex(cp_pmic_rd(CP_VCN33_2_MULTI)); out("\n");

	wr32(CP_RGU + 0x018, rd32(CP_RGU + 0x018) | (1u << 12) | (0x88u << 24)); /* hold MCU reset */
	__asm__ volatile("dsb sy" ::: "memory");
	wr32(CP_INFRA + 0xc4, 1u << 28);                       /* ccif4_ap gate on (CLR) */
	__asm__ volatile("dsb sy" ::: "memory");
	domain_ok = cp_domain_on();
	out("domain: status "); out_hex(rd32(CP_SPM + 0x160)); out("/");
	out_hex(rd32(CP_SPM + 0x164)); out(domain_ok ? " on\n" : " FAILED\n");

	if (domain_ok) {
		wr32(CP_PERICFG + 0x438, rd32(CP_PERICFG + 0x438) | 1u);  /* CON_PWR_ON */
		__asm__ volatile("dsb sy" ::: "memory");
		dbg_delay_us(10);
		id_ok = cp_poll_eq(CP_MISC_OFF + 0x10, 0x10020600u, 10, 20); /* CONSYS_IP_VER_ID */
		id = rd32(CP_MISC_OFF + 0x10);
		out("IP_VER "); out_hex(id); out(id_ok ? " ok\n" : " TIMEOUT\n");
		out("HW "); out_hex(rd32(CP_MCU + 0x000));
		out(" FW "); out_hex(rd32(CP_MCU + 0x004));
		out(" CONF "); out_hex(rd32(CP_MISC_OFF + 0x1c) & 0xfu);
		out(" CPUPCR "); out_hex(rd32(CP_HIF_ON + 0x104)); out("\n");

#if CONNSYS_ROMPATCH
		if (id_ok) {
			cp_rompatch_mcu();   /* vendor: dl_rom_patch, inside the chip-ID poll */
		}
#endif
		wr32(CP_RGU + 0x018, (rd32(CP_RGU + 0x018) & ~(1u << 12)) | (0x88u << 24)); /* release */
		__asm__ volatile("dsb sy" ::: "memory");
		cp_poll_eq(CP_MCU + 0x600, 0x1d1eu, 25, 20);   /* vendor stops at ~11; give a slow boot room */
		alive = rd32(CP_MCU + 0x600);
		out("MCU alive reg "); out_hex(alive); out(alive == 0x1d1eu ? " ok\n" : " TIMEOUT\n");
		out("  +0x16c "); out_hex(rd32(CP_MCU + 0x16c));
		out(" CPUPCR "); out_hex(rd32(CP_HIF_ON + 0x104)); out("\n");
	}

	/* vendor power-off: reg_ctrl(0) with the not-co-clock branch */
	wr32(CP_PERICFG + 0x438, 0);                           /* clean CON_STA_REG */
	cp_domain_off();
	dbg_delay_us(100);
	wr32(CP_PCCIF4 + 0x14, 0xff);                          /* AP PCCIF4 ACK */
	wr32(CP_INFRA + 0xc0, 1u << 28);                       /* ccif4_ap gate off (SET) */
	__asm__ volatile("dsb sy" ::: "memory");
	cp_vcn28_off();
	cp_pinmux_off();
	cp_vcn18_off();
	out("vendor off done: spm "); out_hex(rd32(CP_SPM + 0x160)); out("/");
	out_hex(rd32(CP_SPM + 0x164)); out("\n");

	/* restore the pre-test state */
	cp_pmic_wr(CP_VCN18_CON0, s_v18_con0);
	cp_pmic_wr(CP_VCN18_OP_EN, s_v18_en);
	cp_pmic_wr(CP_VCN18_OP_CFG, s_v18_cfg);
	cp_pmic_wr(CP_VCN33_1_MULTI, s_v331_m);
	cp_pmic_wr(CP_VCN33_1_ANA, s_v331_a);
	cp_pmic_wr(CP_VCN33_2_CON0, s_v332_con0);
	cp_pmic_wr(CP_VCN33_2_OP_EN, s_v332_en);
	cp_pmic_wr(CP_VCN33_2_OP_CFG, s_v332_cfg);
	cp_pmic_wr(CP_VCN33_2_MULTI, s_v332_m);
	cp_pmic_wr(CP_VCN33_2_ANA, s_v332_a);
	wr32(CP_PINMUX + 0x430, s_pin430);
	wr32(CP_PINMUX + 0x440, s_pin440);
	wr32(CP_DRIVING, s_drive);
	wr32(CP_SPM + 0x320, (rd32(CP_SPM + 0x320) & ~0x1fu) | (s_ctrl & 0x1fu));
	if (s_prot0 & 0x46000u) {
		wr32(CP_INFRA + 0x2a0, s_prot0 & 0x46000u);
	}
	wr32(CP_INFRA + 0x2a4, (~s_prot0) & 0x46000u);
	if (s_prot1 & 0x400u) {
		wr32(CP_INFRA + 0x2a8, s_prot1 & 0x400u);
	}
	wr32(CP_INFRA + 0x2ac, (~s_prot1) & 0x400u);
	wr32(CP_PERICFG + 0x438, s_ccu);
	if (s_gate & (1u << 28)) {
		wr32(CP_INFRA + 0xc0, 1u << 28);
	} else {
		wr32(CP_INFRA + 0xc4, 1u << 28);
	}
	wr32(CP_RGU + 0x018, (s_rgu & 0x00ffffffu) | (0x88u << 24));
	__asm__ volatile("dsb sy" ::: "memory");

	out("restored: spm "); out_hex(rd32(CP_SPM + 0x160)); out("/");
	out_hex(rd32(CP_SPM + 0x164)); out(" ctrl "); out_hex(rd32(CP_SPM + 0x320));
	out("\nprotect req "); out_hex(rd32(CP_INFRA + 0x220) & 0x46000u);
	out(" ack "); out_hex(rd32(CP_INFRA + 0x228) & 0x46000u);
	out(" | "); out_hex(rd32(CP_INFRA + 0x250) & 0x400u);
	out(" "); out_hex(rd32(CP_INFRA + 0x258) & 0x400u); out("\n");
	out("rgu "); out_hex(rd32(CP_RGU + 0x018));
	out(" vcn18con0 "); out_hex(cp_pmic_rd(CP_VCN18_CON0));
	out(" multi1 "); out_hex(cp_pmic_rd(CP_VCN33_1_MULTI));
	out(" multi2 "); out_hex(cp_pmic_rd(CP_VCN33_2_MULTI)); out("\n");
	out("POWER_ON test: done\n");
	fbc.scale = 1;
}
#endif

#define FDT_MAGIC       0xd00dfeedu
#define FDT_BEGIN_NODE  1
#define FDT_END_NODE    2
#define FDT_PROP        3
#define FDT_NOP         4
#define FDT_END         9

static uint32_t
dt_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int
dt_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* `needle` anywhere in the first `len` bytes of `hay` (which may hold several NUL-separated strings) */
static int
dt_contains(const char *hay, uint32_t len, const char *needle)
{
	for (uint32_t i = 0; i < len; i++) {
		uint32_t j = 0;

		while (needle[j] && i + j < len && hay[i + j] == needle[j]) {
			j++;
		}
		if (!needle[j]) {
			return 1;
		}
	}
	return 0;
}

static int
dt_wanted(const char *text, uint32_t len)
{
	static const char *words[] = { "consys", "conninfra", "connsys", "wifi", "wlan", "gps",
	    /* and the sensors (27 October): how the accelerometer and the rest are reached */
	    "sensor", "accel", "gsensor", "gyro", "alsps", "magnet", "scp",
	    /* and the bridge to CONNSYS that WMT talks through (28 October) */
	    "btif" };

	for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
		if (dt_contains(text, len, words[i])) {
			return 1;
		}
	}
	return 0;
}

static uint32_t
dt_len(const char *s)
{
	uint32_t n = 0;

	while (s[n]) {
		n++;
	}
	return n;
}

static void
dt_words(const char *what, const uint8_t *value, uint32_t len)
{
	out("    ");
	out(what);
	out(":");
	for (uint32_t i = 0; i + 4 <= len && i < 4 * 48; i += 4) {
		out(" ");
		out_hex(dt_be32(value + i));
	}
	out("\n");
}

static void
connsys_dt_report(uint64_t dtb)
{
	const uint8_t *fdt = (const uint8_t *)(uintptr_t)dtb;
	const uint8_t *structs, *p, *end;
	const char *strings;
	/* the node being walked, and its parent's cell sizes, a level per depth */
	struct {
		const char *name;
		const uint8_t *compatible, *reg, *interrupts, *size, *ranges;
		uint32_t compatible_len, reg_len, interrupts_len, size_len, ranges_len;
		uint32_t address_cells, size_cells;     /* this node's own #address-cells/#size-cells, for its children */
	} level[24];
	int depth = -1;
	unsigned shown = 0;

	if (dtb == 0 || dt_be32(fdt) != FDT_MAGIC) {
		out("connsys: no flattened device tree from LK\n");
		return;
	}
	structs = fdt + dt_be32(fdt + 8);
	strings = (const char *)(fdt + dt_be32(fdt + 12));
	end = structs + dt_be32(fdt + 36);
	out("connsys: Android's device tree, the nodes that say consys/conninfra/wifi/gps:\n");
	for (p = structs; p < end;) {
		uint32_t token = dt_be32(p);

		p += 4;
		if (token == FDT_BEGIN_NODE) {
			const char *name = (const char *)p;

			p += (dt_len(name) + 1 + 3) & ~3u;
			if (++depth >= 24) {
				out("connsys: the tree is deeper than this walk keeps; stopped\n");
				return;
			}
			level[depth].name = name;
			level[depth].compatible = level[depth].reg = level[depth].interrupts = NULL;
			level[depth].size = level[depth].ranges = NULL;
			level[depth].compatible_len = level[depth].reg_len = level[depth].interrupts_len = 0;
			level[depth].size_len = level[depth].ranges_len = 0;
			level[depth].address_cells = 2;
			level[depth].size_cells = 1;
		} else if (token == FDT_PROP) {
			uint32_t len = dt_be32(p), name_offset = dt_be32(p + 4);
			const char *prop = strings + name_offset;
			const uint8_t *value = p + 8;

			p += 8 + ((len + 3) & ~3u);
			if (depth < 0) {
				continue;
			}
			if (dt_streq(prop, "compatible")) {
				level[depth].compatible = value;
				level[depth].compatible_len = len;
			} else if (dt_streq(prop, "reg")) {
				level[depth].reg = value;
				level[depth].reg_len = len;
			} else if (dt_streq(prop, "interrupts")) {
				level[depth].interrupts = value;
				level[depth].interrupts_len = len;
			} else if (dt_streq(prop, "size")) {         /* reserved memory placed by the kernel: how much */
				level[depth].size = value;
				level[depth].size_len = len;
			} else if (dt_streq(prop, "alloc-ranges")) { /* ... and where it may go */
				level[depth].ranges = value;
				level[depth].ranges_len = len;
			} else if (dt_streq(prop, "#address-cells") && len == 4) {
				level[depth].address_cells = dt_be32(value);
			} else if (dt_streq(prop, "#size-cells") && len == 4) {
				level[depth].size_cells = dt_be32(value);
			}
		} else if (token == FDT_END_NODE) {
			if (depth < 0) {
				break;
			}
			const char *name = level[depth].name;
			int wanted = dt_wanted(name, dt_len(name)) ||
			    (level[depth].compatible && dt_wanted((const char *)level[depth].compatible, level[depth].compatible_len));

			if (wanted && shown < 48) {
				shown++;
				out("  ");
				out(depth > 0 ? level[depth - 1].name : "");
				out("/");
				out(name);
				if (depth > 0) {
					out(" (parent cells: address ");
					out_dec(level[depth - 1].address_cells);
					out(", size ");
					out_dec(level[depth - 1].size_cells);
					out(")");
				}
				out("\n");
				if (level[depth].compatible) {
					out("    compatible:");
					for (uint32_t i = 0; i < level[depth].compatible_len;) {
						const char *s = (const char *)level[depth].compatible + i;

						out(" ");
						out(s);
						i += dt_len(s) + 1;
					}
					out("\n");
				}
				if (level[depth].reg) {
					dt_words("reg", level[depth].reg, level[depth].reg_len);
				}
				if (level[depth].interrupts) {
					dt_words("interrupts", level[depth].interrupts, level[depth].interrupts_len);
				}
				if (level[depth].size) {
					dt_words("size", level[depth].size, level[depth].size_len);
				}
				if (level[depth].ranges) {
					dt_words("alloc-ranges", level[depth].ranges, level[depth].ranges_len);
				}
			}
			depth--;
		} else if (token == FDT_NOP) {
			continue;
		} else {
			break;                          /* FDT_END, or something this walk does not know */
		}
	}
	out("connsys: ");
	out_dec(shown);
	out(" nodes\n");
}
