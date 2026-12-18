/*
 * mtk_emi=1: take the CONNSYS EMI window (4 MiB at 0xff000000) for XNU: zero it, point the
 * AP's EMI remap at it and lock MPU region 27 through TF-A. The loader no longer does any of
 * this; it only keeps the window out of XNU's RAM map (devices/rosemary/loader.h).
 *
 * Sources: mtk/loader/mtkconnsys.h connsys_emi_setup()/cp_emi_mpu_region27() (the same
 * sequence, measured on the phone 2026-12-12: remap 0xff00/0x1000, smc=0x0 twice);
 * mpu_v1.c emi_mpu_smc_protect -> MTK_SIP_KERNEL_EMIMPU_SET.
 */
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "hakios.mtk6785_emi.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

int hakios_mtk6785_emi_owned;
uintptr_t hakios_mtk6785_emi_window;

/* TF-A EMI MPU set: x0 = MTK_SIP_KERNEL_EMIMPU_SET (SMC64), x1..x3 start/end/APC. */
static uint64_t
smc_emimpu_set(uint32_t start, uint32_t end, uint32_t apc)
{
	register uint64_t x0 __asm__("x0") = 0x82000262ULL | (1ULL << 30);
	register uint64_t x1 __asm__("x1") = start;
	register uint64_t x2 __asm__("x2") = end;
	register uint64_t x3 __asm__("x3") = apc;

	__asm__ volatile("smc #0"
	    : "+r"(x0)
	    : "r"(x1), "r"(x2), "r"(x3)
	    : "x4", "x5", "x6", "x7", "memory");
	return x0;
}

static const char *
owner_name(enum mtk6785_emi_owner owner)
{
	switch (owner) {
	case MTK6785_EMI_TAKE: return "taking it";
	case MTK6785_EMI_ALREADY: return "already remapped here";
	case MTK6785_EMI_STALE: return "stale from the previous boot, taking it";
	}
	return "unknown";
}

void
hakios_mtk6785_emi_init(void)
{
	uint32_t arg = 0;

	hakios_mtk6785_emi_owned = 0;
	hakios_mtk6785_emi_window = 0;
	if (!PE_parse_boot_argn("mtk_emi", &arg, sizeof(arg)) || arg != 1) {
		return;
	}
	vm_offset_t infra = ml_io_map(MTK6785_EMI_INFRA, 0x1000);
	if (!infra) {
		printf("mtk6785emi: INFRACFG_AO not mappable; window left alone\n");
		return;
	}
	volatile uint32_t *remap = (volatile uint32_t *)(infra + MTK6785_EMI_REMAP);
	volatile uint32_t *peri = (volatile uint32_t *)(infra + MTK6785_EMI_PERI);
	uint32_t mapping = *remap, periv = *peri;
	enum mtk6785_emi_owner owner = mtk6785_emi_owner_of(mapping, periv);

	printf("mtk6785emi: window %#llx + %#x, remap %#x/%#x: %s\n",
	    (unsigned long long)MTK6785_EMI_PA, MTK6785_EMI_SIZE, mapping, periv, owner_name(owner));
	/*
	 * 0x380 is CONNSYS's own remap: while the CONN domain is up, the register describes a
	 * running radio and neither it nor MPU region 27 may be touched (stage C then refuses).
	 */
	vm_offset_t spm = ml_io_map(MTK6785_EMI_SPM, 0x1000);
	if (!spm) {
		printf("mtk6785emi: SPM not mappable; window left alone\n");
		return;
	}
	uint32_t status = *(volatile uint32_t *)(spm + MTK6785_EMI_PWR_STATUS);
	uint32_t status2 = *(volatile uint32_t *)(spm + MTK6785_EMI_PWR_STATUS2);

	if ((status | status2) & MTK6785_EMI_PWR_ACK) {
		printf("mtk6785emi: CONN is powered (SPM %#x/%#x); window and MPU region 27 left alone\n",
		    status, status2);
		return;
	}
	/*
	 * One mapping for both stages. io_map.c's io_submap is 8 MiB, and a second 4 MiB mapping
	 * of this window panicked in kmem_alloc on the phone (2026-12-13); stage C reuses this VA.
	 */
	vm_offset_t window = ml_io_map((vm_offset_t)MTK6785_EMI_PA, MTK6785_EMI_SIZE);

	if (!window) {
		printf("mtk6785emi: window not mappable; remap and MPU region 27 untouched\n");
		return;
	}
	hakios_mtk6785_emi_window = window;
	if (owner != MTK6785_EMI_ALREADY) {
		uint32_t dirty = 0;
		volatile uint32_t *words = (volatile uint32_t *)hakios_mtk6785_emi_window;

		for (uint32_t i = 0; i < MTK6785_EMI_SIZE / 4; i++) {
			if (words[i] != 0) {
				dirty++;
			}
			words[i] = 0;
		}
		__asm__ volatile("dsb sy" ::: "memory");
		printf("mtk6785emi: %u words were not zero\n", dirty);
		*remap = mtk6785_emi_remap_value();
		*peri = MTK6785_EMI_PERI_VAL;
		__asm__ volatile("dsb sy" ::: "memory");
	}
	printf("mtk6785emi: remap now %#x/%#x\n", *remap, *peri);

	uint32_t apc[2];
	uint32_t start = mtk6785_emi_remap_value() | (MTK6785_EMI_MPU_REGION << 24);
	uint32_t end = (uint32_t)((MTK6785_EMI_PA + MTK6785_EMI_SIZE - 1) >> 16) & 0xfffffu;

	mtk6785_emi_apc(apc);
	int accepted = 1;
	for (int group = 1; group >= 0; group--) {
		uint64_t ret = smc_emimpu_set(start, end | ((uint32_t)group << 24), apc[group]);

		printf("mtk6785emi: MPU region 27 dgroup %d: smc=%#llx\n", group, ret);
		accepted = accepted && ret == 0;
	}
	hakios_mtk6785_emi_owned = accepted;
	printf(accepted ? "mtk6785emi: done; the window is XNU's\n" :
	    "mtk6785emi: MPU region 27 was not accepted; stage C will refuse\n");
}
