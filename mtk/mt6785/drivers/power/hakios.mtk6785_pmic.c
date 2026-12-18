/* Shared read-only MT6359 access: one owner of WACS2 for keys, Mali and BATON. */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "hakios.mtk6785.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define PWRAP_PHYS        0x1000d000    /* mt6785.dts: pwrap@1000d000 */
#define PWRAP_TIMEOUT_US  10000         /* mt6785 pwrap_hal.h: TIMEOUT_WAIT_IDLE / TIMEOUT_READ */

/* MT6359 register addresses, from mt6359-registers.h. */
#define BATON_ANA_CON0    0x0e08
#define BATON_ANA_MON0    0x0e0a
#define BATON_CON1        0x0e8a
#define BATON_CON2        0x0e8c

static LCK_GRP_DECLARE(pwrap_group, "mtk6785_pwrap");
static LCK_MTX_DECLARE(pwrap_lock, &pwrap_group);
static vm_offset_t pwrap;

static uint32_t
pwrap_read(void *base, uint32_t offset)
{
	return *(volatile uint32_t *)((uintptr_t)base + offset);
}

static void
pwrap_write(void *base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)((uintptr_t)base + offset) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t
pwrap_ticks(__unused void *base)
{
	return mach_absolute_time();
}

/* The caller may use values only on success. A multi-register sample cannot interleave with keys. */
bool
hakios_mtk6785_pmic_read(const uint16_t *regs, uint16_t *values, unsigned count)
{
	bool ok;
	struct mtk6785_wacs2 io = { .read = pwrap_read, .write = pwrap_write, .ticks = pwrap_ticks };

	lck_mtx_lock(&pwrap_lock);
	if (!pwrap) {
		pwrap = ml_io_map(PWRAP_PHYS, 0x1000);
	}
	io.context = (void *)pwrap;
	clock_interval_to_absolutetime_interval(PWRAP_TIMEOUT_US, NSEC_PER_USEC, &io.timeout);
	ok = pwrap != 0;
	for (unsigned i = 0; ok && i < count; i++) {
		ok = mtk6785_wacs2_read(&io, regs[i], &values[i]);
	}
	lck_mtx_unlock(&pwrap_lock);
	return ok;
}

/*
 * One register write through the same owner and mapping as the reads. The caller must treat the
 * value as unverified until it reads the register back; WACS2 has no completion for a write.
 */
bool
hakios_mtk6785_pmic_write(uint16_t reg, uint16_t value)
{
	bool ok;
	struct mtk6785_wacs2 io = { .read = pwrap_read, .write = pwrap_write, .ticks = pwrap_ticks };

	lck_mtx_lock(&pwrap_lock);
	if (!pwrap) {
		pwrap = ml_io_map(PWRAP_PHYS, 0x1000);
	}
	io.context = (void *)pwrap;
	clock_interval_to_absolutetime_interval(PWRAP_TIMEOUT_US, NSEC_PER_USEC, &io.timeout);
	ok = pwrap != 0 && mtk6785_wacs2_write(&io, reg, value);
	lck_mtx_unlock(&pwrap_lock);
	return ok;
}

SYSCTL_DECL(_kern_hakios);
static int battery_present = -1;
SYSCTL_INT(_kern_hakios, OID_AUTO, mtk6785_battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "MT6359 BATON at boot: -1 unknown, 0 absent, 1 present");

static void
battery_probe(__unused void *arg, __unused wait_result_t result)
{
	static const uint16_t regs[] = {
		BATON_ANA_CON0, BATON_CON1, BATON_CON2, BATON_ANA_MON0, BATON_ANA_MON0, BATON_CON2,
		MTK6785_PMIC_RTC_AL_MTH,
	};
	uint16_t v[sizeof(regs) / sizeof(regs[0])];
	int soc;

	/*
	 * The power source is an IOService: make it once the rest of the kernel has settled, not in the
	 * first seconds of init (a report here is what launches HakiosBattery).
	 */
	delay_for_interval(20, NSEC_PER_SEC);
	if (!hakios_mtk6785_pmic_read(regs, v, sizeof(v) / sizeof(v[0]))) {
		printf("mtk6785battery: presence unknown (WACS2 unavailable); no fuel-gauge data\n");
		return;
	}
	battery_present = mtk6785_baton_presence(v[0], v[1], v[2], v[3], v[4], v[5]);
	printf("mtk6785battery: %s (BATON %#x/%#x, debounce %#x/%#x, monitor %#x/%#x); no fuel-gauge data\n",
	    battery_present < 0 ? "presence unknown" : battery_present ? "present" : "absent",
	    v[0], v[1], v[2], v[5], v[3], v[4]);

	/*
	 * The MT6359's RTC_AL_MTH carries the charge the boot chain last left for the UI (bits 14:8),
	 * the same register the MT6358 boards read (tanzanite-xnu-kernel's mtk_battery.c). It is not a
	 * fuel gauge: Darwin gets one reading at boot, and charging state is left to the charger probe.
	 */
	soc = mtk6785_soc_from_rtc(v[6]);
	if (soc >= 0 && battery_present > 0) {
		int external = 0, status = 2;   /* POWER_SUPPLY_STATUS_DISCHARGING until the charger says otherwise */
		struct hakios_battery_state state = { .size = sizeof(state) };

		hakios_mtk6785_charger_state(&external, &status);
		state.percent_hundredths = soc * 100;
		state.present = 1;
		state.external = external;
		state.status = status;

		hakios_battery_report(&state);
		printf("mtk6785battery: state of charge %d%% (RTC_AL_MTH %#x), reported to Darwin\n", soc, v[6]);
	} else {
		printf("mtk6785battery: no state of charge (RTC_AL_MTH %#x)\n", v[6]);
	}
}

void
hakios_mtk6785_battery_probe_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("mtk_battery_probe", &on, sizeof(on)) || on != 1) {
		return;
	}
	if (kernel_thread_start(battery_probe, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("mtk6785battery: cannot start probe; presence unknown\n");
	}
}
