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

#include "hakios.mtk6785.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define KPD_PHYS        0x10010000
#define KP_MEM1         0x0004          /* keys 0..15, a bit clear while the key is down */
#define KP_MEM2         0x0008
#define KP_MEM3         0x000c
#define KP_MEM4         0x0010
#define KP_MEM5         0x0014
#define KP_DEBOUNCE     0x0018
#define KP_SEL          0x0020
#define KP_EN           0x0024          /* mt6768/hal_kpd.h: KP_EN, enable_kpd() */

#define MT6359_TOPSTATUS    0x2a        /* mt6359-registers.h: PMIC_PWRKEY_DEB_ADDR */
#define PWRKEY_DEB          (1u << 1)   /* clear while the power key is down */

static vm_offset_t kpd;

static inline uint32_t
rd(vm_offset_t base, uint32_t at)
{
	return *(volatile uint32_t *)(base + at);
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
	static const uint16_t topstatus = MT6359_TOPSTATUS;
	uint32_t log = 0, presses = 0;

	PE_parse_boot_argn("keylog", &log, sizeof(log));
	kpd = ml_io_map(KPD_PHYS, 0x1000);
	if (kpd == 0) {
		printf("mtk6785keys: cannot map the keypad\n");
		return;
	}
	/*
	 * The keypad block is not left scanning by LK: the vendor's kpd.c enables it
	 * (KP_EN=1) and sets the debounce. Without this KP_MEM1 stays 0xffff.
	 */
	*(volatile uint16_t *)(kpd + KP_DEBOUNCE) = 1024;
	*(volatile uint16_t *)(kpd + KP_EN) = 1;
	__asm__ volatile("dsb sy" ::: "memory");
	delay(2000);
	printf("mtk6785keys: keypad enabled (DEB %u, EN %#x), MEM1 %#x\n",
	    *(volatile uint16_t *)(kpd + KP_DEBOUNCE), *(volatile uint16_t *)(kpd + KP_EN), rd(kpd, KP_MEM1));

	for (unsigned tick = 1;; tick++) {
		uint32_t mem = rd(kpd, KP_MEM1);
		uint16_t top = 0;
		bool pmic_ok = hakios_mtk6785_pmic_read(&topstatus, &top, 1);
		bool now[3];

		now[0] = !(mem & (1u << 0));
		now[1] = !(mem & (1u << 1));
		now[2] = !(top & PWRKEY_DEB);
		if (tick == 1) {
			printf("mtk6785keys: poll 20 ms; keypad %#x, PMIC %s\n", mem,
			    pmic_ok ? "reachable" : "unavailable");
		}

		for (unsigned i = 0; i < 3; i++) {
			struct key *k = &keys[i];

			if (i == 2 && !pmic_ok) {
				k->seen = k->down;    /* missing sample, not a release; restart debounce */
				continue;
			}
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
			printf("mtk6785keys: so far %u presses; keypad %#x, PMIC status %s%#x\n",
			    presses, mem, pmic_ok ? "" : "unavailable, not ", top);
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
