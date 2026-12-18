/* Host tests of the MT6785 EMI window policy: remap ownership and the region 27 APC words.
 * The SMC call and the 4 MiB zero cannot run here; the values are cross-checked against
 * mtk/loader/mtkconnsys.h cp_emi_mpu_region27(), which the phone accepted (smc=0x0 twice). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "hakios.mtk6785_emi.h"

int
main(void)
{
	uint32_t apc[2];

	assert(MTK6785_EMI_PA == 0xff000000ULL);
	assert(MTK6785_EMI_SIZE == 0x400000u);
	assert(mtk6785_emi_remap_value() == 0xff00u);

	/* A clear remap means nobody owns the window yet. */
	assert(mtk6785_emi_owner_of(0, 0) == MTK6785_EMI_TAKE);
	assert(mtk6785_emi_owner_of(0, MTK6785_EMI_PERI_VAL) == MTK6785_EMI_TAKE);
	/* The exact pair the proven loader writes, and a partial match: done. */
	assert(mtk6785_emi_owner_of(mtk6785_emi_remap_value(), MTK6785_EMI_PERI_VAL) ==
	    MTK6785_EMI_ALREADY);
	assert(mtk6785_emi_owner_of(mtk6785_emi_remap_value(), 0) == MTK6785_EMI_STALE);
	/*
	 * A value left by the previous Android boot, measured on the phone 2026-12-12:
	 * 0x8000 = 0x80000000 >> 16 (Android WLAN's window). Register 0x380 is CONNSYS's own
	 * mapping and nothing in XNU uses WLAN/GPS/modem, so it is stale and taken.
	 */
	assert(mtk6785_emi_owner_of(0x8000u, MTK6785_EMI_PERI_VAL) == MTK6785_EMI_STALE);
	assert(mtk6785_emi_owner_of(0x1234u, MTK6785_EMI_PERI_VAL) == MTK6785_EMI_STALE);

	mtk6785_emi_apc(apc);
	assert(apc[0] == 0x80b6da28u);
	assert(apc[1] == 0x00b6db6du);

	/* Decode the 3-bit domains back: d0 and d2 open, d1 and d3..d15 forbidden, LOCK set. */
	for (unsigned d = 0; d < 16; d++) {
		uint32_t word = apc[d / 8];
		uint32_t field = (word >> (3 * (d % 8))) & 7u;
		uint32_t want = (d == 0 || d == 2) ? 0u : 5u;

		assert(field == want);
	}
	assert((apc[0] & 0x80000000u) && !(apc[1] & 0x80000000u));

	/* Region 27 address fields as TF-A receives them (PA and end are 64 KiB based). */
	uint32_t start = mtk6785_emi_remap_value() | (MTK6785_EMI_MPU_REGION << 24);
	uint32_t end = (uint32_t)((MTK6785_EMI_PA + MTK6785_EMI_SIZE - 1) >> 16) & 0xfffffu;

	assert(start == 0x1b00ff00u);
	assert(end == 0xff3fu);

	puts("MT6785 EMI window: all tests passed");
	return 0;
}
