#ifndef _HAKIOS_MTK6785_EMI_H_
#define _HAKIOS_MTK6785_EMI_H_

#include <stdint.h>

/*
 * The CONNSYS EMI window, owned by XNU (stage A). The loader only keeps it out of XNU's
 * memory map; mtk_emi=1 zeroes it, points the AP's EMI remap at it and locks MPU region 27.
 *
 * Sources: mt6785.dts infracfg_ao@10001000 and consys@18002000; the same window and registers
 * as mtk/loader/mtkconnsys.h CONNSYS_EMI_SETUP, proven on the phone 2026-12-12; MPU region 27
 * as mpu_v1.c emi_mpu_smc_protect (MTK_SIP_KERNEL_EMIMPU_SET).
 */
#define MTK6785_EMI_PA         0xff000000ULL
#define MTK6785_EMI_SIZE       0x400000u
#define MTK6785_EMI_INFRA      0x10001000ULL
#define MTK6785_EMI_REMAP      0x380u    /* = (PA >> 16) & 0xfffff */
#define MTK6785_EMI_PERI       0x388u    /* = INFRACFG_AO base >> 16 */
#define MTK6785_EMI_PERI_VAL   0x1000u
#define MTK6785_EMI_MPU_REGION 27u
/* mt6785.dts sleep@10006000; bit 1 of both banks is the CONN power acknowledgement. */
#define MTK6785_EMI_SPM         0x10006000ULL
#define MTK6785_EMI_PWR_STATUS  0x160u
#define MTK6785_EMI_PWR_STATUS2 0x164u
#define MTK6785_EMI_PWR_ACK     (1u << 1)


enum mtk6785_emi_owner {
	MTK6785_EMI_TAKE,     /* remap clear: XNU takes the window this boot */
	MTK6785_EMI_ALREADY,  /* remap already points at it (loader or an earlier owner) */
	MTK6785_EMI_STALE,    /* remap left by the previous Android boot (or its WLAN); taken */
};

static inline uint32_t
mtk6785_emi_remap_value(void)
{
	return (uint32_t)((MTK6785_EMI_PA >> 16) & 0xfffffu);
}

/*
 * Register 0x380 is the CONNSYS EMI mapping itself (CONSYS_EMI_MAPPING_OFFSET in
 * connectivity/common/common_main/platform/mt6785.c), written unconditionally by
 * consys_emi_set_remapping_reg() before every CONNSYS power-on; the MD direct path uses 0x39c,
 * so a value here belongs to CONNSYS. A non-zero value that is not ours survived the previous
 * boot: measured on the phone 2026-12-12, remap 0x8000 (0x80000000 >> 16, Android's WLAN
 * window of the prior boot) after a reboot into XNU. Nothing in XNU drives WLAN, GPS or the
 * modem, so taking it is what the vendor does at power-on; the old value is logged.
 */
static inline enum mtk6785_emi_owner
mtk6785_emi_owner_of(uint32_t mapping, uint32_t peri)
{
	if (mapping == mtk6785_emi_remap_value() && peri == MTK6785_EMI_PERI_VAL) {
		return MTK6785_EMI_ALREADY;
	}
	return mapping == 0 ? MTK6785_EMI_TAKE : MTK6785_EMI_STALE;
}

/*
 * APC for region 27: 3 bits per domain, d0 NO_PROTECTION, d1 FORBIDDEN, d2 NO_PROTECTION,
 * d3..d15 FORBIDDEN, LOCK in group 0 (vendor SET_ACCESS_PERMISSION(..., LOCK, F,F,F,F,F,F,F,
 * F,F,F,F,F,F, NP,F,NP), mpu_v1.h dgroup 2; MT6785 has 16 domains of 3 bits).
 */
static inline void
mtk6785_emi_apc(uint32_t apc[2])
{
	static const uint8_t permission[16] = { 0, 5, 0, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5 };

	apc[0] = 0x80000000u;   /* LOCK */
	apc[1] = 0;
	for (unsigned j = 0; j < 8; j++) {
		apc[0] |= (uint32_t)(permission[j] & 7u) << (3 * j);
		apc[1] |= (uint32_t)(permission[8 + j] & 7u) << (3 * j);
	}
}

void hakios_mtk6785_emi_init(void);

/*
 * Set by hakios_mtk6785_emi_init() when this boot owns the window: the remap and INFRACFG_AO
 * values are ours and TF-A accepted MPU region 27 for both dgroups. Stage C (mtk_wifi_rompatch)
 * refuses to power CONN and download patches unless this is set.
 */
extern int hakios_mtk6785_emi_owned;

/*
 * The window's kernel VA, mapped once by hakios_mtk6785_emi_init(). Stage C writes the ROM
 * patches through it. A second ml_io_map() of the same 4 MiB would exceed io_map.c's 8 MiB
 * io_submap and panic in kmem_alloc (measured on the phone 2026-12-13).
 */
extern uintptr_t hakios_mtk6785_emi_window;

#endif
