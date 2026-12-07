/*
 * The buttons of an MT6785 phone (Redmi Note 10S, `rosemary`), as a source of button presses for
 * /dev/hakios-touch (sys/hakios.input.h). Only with boot-arg buttons=2.
 *
 * Android's device tree says where they are (mediatek/mt6785.dts, the kp@10010000 node):
 *   volume up    the SoC's keypad controller, key 0 of its map (0x73)
 *   volume down  the same, key 1 (0x72)
 *   power        the MT6359 PMIC, reached through the PMIC wrapper at 0x1000d000:
 *                TOPSTATUS (0x2a), bit 1 (PWRKEY_DEB), clear while the key is down.
 * The keypad keeps a bit per key in KP_MEM1 (0x04), clear while the key is down. Nothing
 * interrupts: a thread looks every 20 ms, and a key has to read the same twice in a row before
 * it counts.
 *
 * The MT6359 values are the ones the begonia port measured on the same SoC
 * (kernel/bsd/dev/begonia_buttons.c in tuxymuxy/ios-begonia); the keypad register is the
 * MT6768 layer's, which uses the same MediaTek keypad block.
 *
 * Boot-arg keylog=1: a line for every change, to check the wiring against.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define KPD_PHYS        0x10010000
#define KP_MEM1         0x0004          /* keys 0..15, a bit clear while the key is down */

#define PWRAP_PHYS      0x1000d000
#define PWRAP_WACS2_CMD     0xc20
#define PWRAP_WACS2_RDATA   0xc24
#define PWRAP_WACS2_VLDCLR  0xc28
#define PWRAP_FSM(r)        (((r) >> 16) & 7u)
#define PWRAP_FSM_IDLE      0
#define PWRAP_FSM_WFVLDCLR  6
/* bit 22 is GET_SYS_IDLE2 in the MT6785 vendor wrapper (pmic_wrap/mt6768/pwrap_hal.h): 1 while
 * the wrapper itself is idle. begonia's driver, measured on this SoC, waits for it too. */
#define PWRAP_SYS_IDLE2     (1u << 22)

#define MT6359_TOPSTATUS    0x2a
#define PWRKEY_DEB          (1u << 1)   /* clear while the power key is down */

static vm_offset_t kpd, pwrap;

static inline uint32_t
rd(vm_offset_t base, uint32_t at)
{
	return *(volatile uint32_t *)(base + at);
}

static inline void
wr(vm_offset_t base, uint32_t at, uint32_t value)
{
	*(volatile uint32_t *)(base + at) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
pwrap_wait_fsm(uint32_t state)
{
	for (uint32_t spin = 0; spin < 100000; spin++) {
		if (PWRAP_FSM(rd(pwrap, PWRAP_WACS2_RDATA)) == state) {
			return true;
		}
	}
	return false;
}

/* free for a command: the WACS2 state machine idle and the wrapper reporting its own idle */
static bool
pwrap_wait_idle(void)
{
	for (uint32_t spin = 0; spin < 100000; spin++) {
		uint32_t state = rd(pwrap, PWRAP_WACS2_RDATA);

		if (PWRAP_FSM(state) == PWRAP_FSM_IDLE && (state & PWRAP_SYS_IDLE2) != 0) {
			return true;
		}
	}
	return false;
}

/* One PMIC register through the wrapper's own channel: idle, command, wait for the answer, take it. */
static bool
pmic_read(uint32_t reg, uint32_t *value)
{
	if (!pwrap_wait_idle()) {
		return false;
	}
	wr(pwrap, PWRAP_WACS2_CMD, (reg >> 1) << 16);
	if (!pwrap_wait_fsm(PWRAP_FSM_WFVLDCLR)) {
		return false;
	}
	*value = rd(pwrap, PWRAP_WACS2_RDATA) & 0xffff;
	wr(pwrap, PWRAP_WACS2_VLDCLR, 1);
	return true;
}

struct key {
	const char *name;
	uint32_t button;
	bool down, seen;
};

static struct key keys[3] = {
	{ "volume up", HAKIOS_BUTTON_VOLUME_UP, false, false },
	{ "volume down", HAKIOS_BUTTON_VOLUME_DOWN, false, false },
	{ "power", HAKIOS_BUTTON_LOCK, false, false },
};

static void
keys_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t log = 0, presses = 0;

	PE_parse_boot_argn("keylog", &log, sizeof(log));
	kpd = ml_io_map(KPD_PHYS, 0x1000);
	pwrap = ml_io_map(PWRAP_PHYS, 0x1000);
	if (kpd == 0 || pwrap == 0) {
		printf("mtk6785keys: cannot map the keypad or the PMIC wrapper\n");
		return;
	}
	printf("mtk6785keys: the buttons are looked at every 20 ms; keypad %#x, PMIC status %s\n",
	    rd(kpd, KP_MEM1), pwrap_wait_idle() ? "reachable" : "NOT REACHABLE");

	for (unsigned tick = 1;; tick++) {
		uint32_t mem = rd(kpd, KP_MEM1), top = PWRKEY_DEB;
		bool now[3];

		(void)pmic_read(MT6359_TOPSTATUS, &top);
		now[0] = !(mem & (1u << 0));
		now[1] = !(mem & (1u << 1));
		now[2] = !(top & PWRKEY_DEB);

		for (unsigned i = 0; i < 3; i++) {
			struct key *k = &keys[i];

			/* the same twice in a row, or it is a bounce */
			if (now[i] == k->seen && now[i] != k->down) {
				k->down = now[i];
				hakios_touch_post(k->down ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, k->button, 0, 0);
				presses += k->down;
				if (log) {
					printf("mtk6785keys: %s %s (keypad %#x, PMIC %#x)\n", k->name,
					    k->down ? "down" : "up", mem, top);
				}
			}
			k->seen = now[i];
		}
		if (tick % 3000 == 0) {
			printf("mtk6785keys: so far %u presses; keypad %#x, PMIC status %#x\n", presses, mem, top);
		}
		delay(20000);
	}
}

void
hakios_mtk_keys_init(void)
{
	uint32_t which = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("buttons", &which, sizeof(which)) || which != 2) {
		return;
	}
	if (kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("mtk6785keys: cannot start the thread that reads the buttons\n");
	}
}
