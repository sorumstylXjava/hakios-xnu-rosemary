/*
 * mtkloader: boots XNU on the Infinix Hot 20 (X6826B, MT6768) from boot_a, and brings Android
 * back afterwards with XNU's log in pstore.
 *
 * The boot image's kernel (tools/chainboot.py) is this program, then Android's own kernel Image
 * at CHAIN_OFFSET, then the XNU payload ("XNUP": kernel, ramdisk). Each boot, by the marker:
 *
 *   none     RUN: load XNU, give it LK's framebuffer, arm the watchdog, start it.
 *   RUNNING  XNU was cut short by the watchdog: copy its log from DRAM into ramoops, start
 *            Android.
 *   DONE     XNU came back to us (panic, early exception, orderly end) and its log was saved
 *            then: start Android.
 *
 * The log ends up in /sys/fs/pstore/console-ramoops (4.14 kernels) or
 * /sys/fs/pstore/console-ramoops-0 (4.19 kernels) under Android. See mtkdbg.h for the
 * screen and ramoops output.
 *
 * Display: the panel is video mode and keeps scanning OVL0 layer 0 (LK's framebuffer,
 * 0x787b0000, pitch 2944 = 736 pixels). LK enables per-pixel alpha on that layer, and XNU's
 * console writes 0x00rrggbb pixels: fully transparent. So per-pixel alpha is switched off, and
 * XNU's color table gets alpha 0xff besides.
 */
#include <stdint.h>
#include <stddef.h>
#include "mtkdbg.h"
#include "mtkpwrap.h"
#include "run_state.h"
#include "msdc.h"
#if BOARD_TOUCH_TCM
#include "mtkspi.h"
#include "tcm.h"
#endif
#include "../../xnuloader/identity.h"   /* made from your IPSW by xnuloader/mkidentity.sh */

/* XNU's view of memory: set per board (board.h and the device's loader.h). The X6826B's is one
 * contiguous range that nothing else (LK, Android, TEE, ATF, the framebuffer) uses;
 * 0xc0000000-0xfe000000 is free DRAM on that board. A board that has not chosen one sets
 * BOARD_XNU_MEM_SIZE to 0 and run_xnu() refuses. */
#define SYSTEM_PA           (XNU_PHYS_BASE + 0x08000000ULL)
#define SYSTEM_PART         "xnusys"
/* 0: all of it. Smaller is for trying the path out: packfs will not mount a half image. */
#ifndef SYSTEM_MAX_MB
#define SYSTEM_MAX_MB       0
#endif
/* boot_args.virtBase, as xnuloader/loader.c has it: the kernel's text is 48 MB above it. */
#define KERNEL_VIRT_BASE    0xfffffff004000000ULL
#define XNU_SLIDE           (XNU_PHYS_BASE - KERNEL_VIRT_BASE)
#define PAGE_SIZE_MAX       0x4000ULL

/* Seconds XNU may run before the watchdog resets into Android; 0: run until reset by hand. */
#ifndef XNU_WDT_SECONDS
#define XNU_WDT_SECONDS     0
#endif
/* Seconds after which the second core takes a snapshot of XNU and resets; 0: no watcher. */
#ifndef XNU_WATCH_SECONDS
#define XNU_WATCH_SECONDS   0
#endif

/*
 * The watcher saves the kernel's log into ramoops this often, so a hang (or a manual reset)
 * never costs more than this many seconds of log: the data is in pstore long before the
 * watchdog timeout. 0 disables the periodic snapshot (the timeout still saves one).
 */
#ifndef XNU_LOG_SAVE_SECONDS
#define XNU_LOG_SAVE_SECONDS 10
#endif

/*
 * XNU_RETURN_HOLD: when XNU hands its log back by itself (loader_return_after), keep it on the
 * screen and in ramoops instead of resetting. A reset would boot the loader again, and its
 * plog_reset() would drop the very log that was just saved. The host reads it after a manual
 * reset to fastboot (slot a). Used for test builds; production returns to Android.
 */
#ifndef XNU_RETURN_HOLD
#define XNU_RETURN_HOLD      0
#endif

/* Keep the primary off the Android chain path after running XNU. The watcher owns the final log
 * and resets through LK; if it does not reset in time, the primary uses the watchdog instead. */
#ifndef XNU_RETURN_VIA_WATCHER
#define XNU_RETURN_VIA_WATCHER 0
#endif
#define XNU_RETURN_WATCHER_GRACE_MS 5000
/* A single-shot image ignores foreign markers, and chains Android (without rescuing old DRAM)
 * on re-entry with its own RUNNING or DONE marker. Use a fresh boot-arg epoch for each such image. */
#ifndef XNU_IMAGE_EPOCH
#define XNU_IMAGE_EPOCH      0
#endif

/*
 * RESCUE_LOG_NOW: do not start XNU at all. A previous test left the kernel dead in DRAM
 * (a hang, then a manual reset); read its static message buffer back through the payload's
 * symbols, write it into ramoops, then chain Android. Used once, to get the log of a run
 * whose timer never fired. Off in every normal build.
 */
#ifndef RESCUE_LOG_NOW
#define RESCUE_LOG_NOW      0
#endif
/*
 * MARKER_CLEAR: one-off recovery build. A previous XNU run left MARK_RUNNING in the bprz word;
 * every later boot then calls rescue_log(), which reads the old kernel's page tables and message
 * buffer and can crash when that state is stale (lk_crash, back to fastboot). This build clears
 * the marker and chains Android, without starting XNU. Off in every normal build.
 */
/*
 * MARKER_ZERO: one-off recovery build. Clear the run-state word, clean the caches over it (a
 * plain marker_set() leaves the store in the cache and a reset drops it), and stop. The next
 * boot of a normal image then sees a clean word and runs XNU. Test build only.
 */
#ifndef MARKER_ZERO
#define MARKER_ZERO         0
#endif
/*
 * MARKER_CLEAR_FIRST: one-time recovery inside a normal build. A MARK_DONE word left by an
 * earlier run would send this boot to chain_android() before XNU ever starts; clear it (and
 * flush) so the run continues. A MARK_RUNNING word is left alone: that is a hang whose log
 * rescue_log() still has to take.
 */
#ifndef MARKER_CLEAR_FIRST
#define MARKER_CLEAR_FIRST  0
#endif
/*
 * MARKER_ZERO_ONCE: clear any run-state word (DONE, RUNNING or garbage) and go on. For the first
 * boot after a build change, when the old word belongs to a kernel whose symbols this payload no
 * longer has -- a rescue would read the wrong memory.
 */
#ifndef MARKER_ZERO_ONCE
#define MARKER_ZERO_ONCE    0
#endif
/*
 * NO_MARKER: the board's run-state word is not used at all -- no reads, no writes, no rescue.
 * For bringing a new kernel up when the word left in DRAM belongs to another build and every
 * marker path (clear, rescue) would read or write memory that no longer means what it did.
 */
#ifndef NO_MARKER
#define NO_MARKER           0
#endif
/*
 * MMU_STATE_TEST: answer "did LK hand over with the MMU on?" without writing memory. The M bit of
 * the current EL's SCTLR decides: on, the loader stops with the watchdog still armed, so LK resets
 * the board every ~36 s (a visible loop); off, it disables the watchdog and sits. Test build only.
 */
#ifndef MMU_STATE_TEST
#define MMU_STATE_TEST      0
#endif
/*
 * ZONE_WRITE_TEST: is the ramoops console zone writable at all this boot? Writes a pattern to a
 * BSS word and to the zone and reads both back. Both good: watchdog off, silence. The zone does
 * not take the write: the watchdog is left armed, so the board resets every ~36 s (blink). No
 * pstore involved, so it works even when nothing can be logged.
 */
#ifndef ZONE_WRITE_TEST
#define ZONE_WRITE_TEST     0
#endif
/*
 * TRACE_TAGS: flush entry, marker decision and boot milestones with the image epoch, CNTPCT
 * and CurrentEL. TRACE_STOP: stop just before jumping (so the loader alone is measured).
 */
/*
 * P0_TEST: prove the program was entered at all. One unique tag in the zone (flushed) and a
 * 10-second watchdog -- a fast reboot loop the eye cannot miss, and it does not depend on any
 * memory being readable. Test build only.
 */
#ifndef P0_TEST
#define P0_TEST             0
#endif
#ifndef TRACE_TAGS
#define TRACE_TAGS          0
#endif
#ifndef TRACE_STOP
#define TRACE_STOP          0
#endif
#ifndef WDT_STAGES
#define WDT_STAGES          0
#endif
#ifndef PRE_P0_ARM
#define PRE_P0_ARM          0
#endif
#ifndef START_WDT_ONLY
#define START_WDT_ONLY      0
#endif
#ifndef PARK_AFTER_P0
#define PARK_AFTER_P0       0
#endif
#ifndef BISECT_AT
#define BISECT_AT           0
#endif
#if TRACE_TAGS
static void trace_tag(const char *where);
#endif
#if BISECT_AT
static void bisect_park(void);
#endif
/*
 * RESCUE_LOG_FIRST: one-off recovery build. Take the XNU log that the previous run left in DRAM
 * (rescue_log reads it through the payload's own symbols), put it in ramoops, and go back to
 * Android. Do this before anything that could overwrite DRAM -- in particular before booting
 * Android again. Test build only.
 */
#ifndef RESCUE_LOG_FIRST
#define RESCUE_LOG_FIRST    0
#endif
/*
 * SKIP_DISPLAY: never touch OVL0/DSI. When LK hands the kernel over with the display block already
 * powered down, the first MMIO read in display_find() can hang the core and XNU is never reached.
 * The loader's own text is lost, but the kernel brings up its framebuffer and the log still goes
 * to ramoops. Test build only.
 */
#ifndef SKIP_DISPLAY
#define SKIP_DISPLAY        0
#endif
/*
 * LOADER_TRACE: write T0..T4 into the ramoops console, cleaning the caches after each one, then
 * stop. The last T that arrives says which early call hangs on this boot: marker_get(), the
 * watchdog writes, display_find() (OVL0 MMIO) or fbcon_init(). Test build only.
 */
#ifndef LOADER_TRACE
#define LOADER_TRACE        0
#endif
/*
 * LOADER_PAINT: fill the whole panel from LK's framebuffer address and stop. No OVL0/DSI MMIO at
 * all: if the panel turns green, the board's framebuffer address is the one the display scans and
 * a failed picture later is the kernel driver's, not the address. Test build only.
 */
#ifndef LOADER_PAINT
#define LOADER_PAINT        0
#endif
#ifndef PAINT_BASE
#define PAINT_BASE          0
#endif
/*
 * OVL_DUMP: report OVL0's state (SRC_CON, both layers' CON/ADDR/PITCH) into the ramoops console,
 * flushing after every line, then stop. One boot says whether the display engine is on at all and
 * which buffer it scans -- the panel itself may be holding LK's picture in command mode.
 */
#ifndef OVL_DUMP
#define OVL_DUMP            0
#endif
#ifndef MARKER_CLEAR
#define MARKER_CLEAR        0
#endif
/*
 * How many processors the device tree offers the kernel. It takes them from the head of
 * core_order below, so what is left of that list is nobody's but ours -- the watcher takes the
 * next one. Leaving all eight in the tree and trusting "cpus=N" to stop the kernel sooner is a
 * guess about its parsing; this is not. XNU_EXTRA_ARGS should carry the same number as "cpus=".
 *
 * A watcher on a core the kernel wants is worse than none: PSCI CPU_ON answers "already on", the
 * kernel counts a processor that never checks in, and every rendezvous between cores waits for
 * it -- which is how a 15 minute run stayed on the Apple logo.
 */
#ifndef XNU_CORES
#define XNU_CORES           4
#endif
_Static_assert(XNU_CORES >= 1 && XNU_CORES <= 7, "one core at least, and one left for the watcher");

/*
 * The processors in the order the kernel is offered them: the one this code runs on first (LK
 * leaves us on core 0), then the two Cortex-A75s, which are about twice the Cortex-A55s, then
 * the rest of the A55s. So "cpus=3" already gives iOS both fast cores.
 */
static const uint8_t core_order[8] = { 0, 7, 6, 1, 2, 3, 4, 5 };
#define WATCH_CORE          core_order[XNU_CORES]
/* Checkpoint for XNU to return at (osfmk/arm/arm_init.c LOADER_CHECKPOINT), 0 = none. */
#ifndef XNU_CHECKPOINT
#define XNU_CHECKPOINT      0
#endif
/* loader_return_after: XNU comes back by itself after that long, with its log (loader_return.c) */
#ifndef XNU_RETURN_AFTER
#define XNU_RETURN_AFTER    "0"
#endif
/* 1: always start XNU (tools/xnu-cycle.sh); 0: Android unless asked once (tools/boot-xnu.sh). */
/* 1: look at the touch screen's SPI and report, then go back to Android (no XNU). */
#ifndef TOUCH_PROBE
#define TOUCH_PROBE         0
#endif
/* 1: wake the GPU and ask it what it is, if Android asked for it (tools/gpu-probe.sh); then Android. */
#ifndef GPU_PROBE
#define GPU_PROBE           0
#endif
/* 1: read the eMMC and report, then go back to Android (no XNU). */
#ifndef MSDC_TEST
#define MSDC_TEST           0
#endif
/* 1: check at EL1 that the timer interrupts arrive at all (diagnostics, leaves GIC state). */
#ifndef TIMER_PROBE
#define TIMER_PROBE         0
#endif
#ifndef MENU_DEFAULT_XNU
#define MENU_DEFAULT_XNU    0
#endif
/*
 * 1: do not start anything. Write a crumb to the ramoops console, paint a colour that says
 * whether the run-state marker was already there, and stop on the spot. Test builds only: one
 * boot of this image proves whether LK starts the program from the slot it booted and whether
 * DRAM keeps the marker across a manual reset (see mtkloader_main).
 */
#ifndef LOADER_SELFTEST
#define LOADER_SELFTEST     0
#endif
/*
 * 1: paint one horizontal band of the LK framebuffer at each step of the entry path, before
 * the menu and before anything that touches a peripheral, then stop. A full-size build (the
 * normal code stays compiled behind a volatile guard), so it runs from the same slot and the
 * same way as the loader that is known to work. The bands say how far the program got when
 * the screen is all there is to read: 0 red after entry, 1 green after marker_get(), 2 blue
 * after wdt_disable(), 3 yellow after display_find(), 4 magenta after fbcon_init(). Test build
 * only: -DLOADER_STAGEBANDS=1.
 */
#ifndef LOADER_STAGEBANDS
#define LOADER_STAGEBANDS    0
#endif
/*
 * 1: write a line into the ramoops console before each early step and keep going, so one boot
 * says both whether LK started this program from the slot it booted and where it stopped:
 * "entered", "marker_get returned", "wdt_disable returned", "display ready". Nothing is painted
 * and nothing halts -- if all is well the normal boot follows and its log lands after the tags.
 * Test build only: -DLOADER_ENTRYTAG=1.
 */
#ifndef LOADER_ENTRYTAG
#define LOADER_ENTRYTAG     0
#endif
/*
 * 1: write one line into the ramoops console, clean the caches over the zone and stop. The one
 * question no earlier test could answer -- whether LK enters this program at all when the display
 * and pstore both stay silent -- with a store that does not depend on the cache state the program
 * was entered with. Test build only: -DLOADER_FLUSHTAG=1.
 */
#ifndef LOADER_FLUSHTAG
#define LOADER_FLUSHTAG      0
#endif
/*
 * 1: the kernel's text console on the screen (-v). It is a slow way to run -- scrolling reads
 * the whole framebuffer back -- and iOS cannot draw while it is on, so a real boot goes without
 * it and the log comes back through the loader instead (v_display = 1 says "graphics mode").
 */
#ifndef XNU_VERBOSE
#define XNU_VERBOSE         0
#endif
/* More for the kernel's command line: cores, the clock (epoch=), whatever a run wants to try. */
/* The serial number iOS is told (the device tree's serial-number): a placeholder, not any real device's. */
#ifndef XNU_SERIAL
#define XNU_SERIAL          "HAKIOS0000000000"
#endif
#ifndef XNU_EXTRA_ARGS
#define XNU_EXTRA_ARGS      "cpus=1"
#endif
/*
 * 1: the system image stays on the eMMC and the kernel reads it as it needs it (emmc_root=1,
 * bsd/dev/redwood_emmc.c), the default; 0: it is read into DRAM here as md0 -- 2.4 GB of the kernel's 4 GB,
 * wired from the start, and three and a half minutes of every boot (run 320).
 *
 * emmc_root is the MT6768's path. A UFS board (MT6785/rosemary) must not take it: the eMMC driver is
 * not built there, and the boot ends in IOFindBSDRoot's panic. XNU_ROOT_UFS is that board's switch --
 * ufs_root=1, mtk/mt6785/drivers/storage/hakios.mtk6785_ufs.c -- and it needs the "xnusys" partition
 * to exist on the UFS's GPT; without one the kernel panics just the same, so the board leaves it 0
 * until the partition is made. With both 0 the root is the RAM disk (rd=md0) alone.
 */
#ifndef XNU_ROOT_EMMC
#define XNU_ROOT_EMMC       1
#endif
#ifndef XNU_ROOT_UFS
#define XNU_ROOT_UFS        0
#endif
#if XNU_ROOT_EMMC && XNU_ROOT_UFS
#error "XNU_ROOT_EMMC and XNU_ROOT_UFS are one board's two halves: pick one"
#elif XNU_ROOT_UFS
#define XNU_ROOT_ARG        "rd=md0 ufs_root=1"      /* (rd=md0 for libignition's "ramdisk" boot) */
#elif XNU_ROOT_EMMC
#define XNU_ROOT_ARG        "rd=md0 emmc_root=1"
#else
#define XNU_ROOT_ARG        "rd=md0"
#endif
/* With the EMI window taken for CONNSYS, the kernel is told where it is (mtkconnsys.h's setup). */
#if CONNSYS_EMI_SETUP
#define XNU_EMI_ARG         " connsys_emi_pa=0xff000000"
#else
#define XNU_EMI_ARG         ""
#endif
#if XNU_VERBOSE
#define XNU_BOOT_ARGS       "debug=0x8 serial=3 " XNU_ROOT_ARG " -v " XNU_EXTRA_ARGS XNU_EMI_ARG " loader_return_after=" XNU_RETURN_AFTER
#else
#define XNU_BOOT_ARGS       "debug=0x8 serial=3 " XNU_ROOT_ARG " " XNU_EXTRA_ARGS XNU_EMI_ARG " loader_return_after=" XNU_RETURN_AFTER
#endif

#define CHAIN_OFFSET        0x40000u
#define KERNEL_PA           0x40080000ULL
#define CHAIN_STUB_PA       0x4a000000ULL

/* These paths need a retained marker to avoid starting XNU all over again after reset. */
#if (XNU_IMAGE_EPOCH || XNU_RETURN_VIA_WATCHER) && (!MARKER_PA || NO_MARKER || MARKER_CLEAR || \
    MARKER_ZERO || MARKER_ZERO_ONCE || MARKER_CLEAR_FIRST || RESCUE_LOG_FIRST || RESCUE_LOG_NOW)
#error "an image epoch or watcher return requires the board's marker without recovery overrides"
#endif
#if XNU_RETURN_VIA_WATCHER && XNU_RETURN_HOLD
#error "hold on return and return via the watcher are mutually exclusive"
#endif

#define MARK_RUNNING        loader_marker(XNU_IMAGE_EPOCH, false)
#define MARK_DONE           loader_marker(XNU_IMAGE_EPOCH, true)

#define MH_MAGIC_64         0xfeedfacfu
#define LC_SEGMENT_64       0x19
#define LC_SYMTAB           0x2
#define LC_UNIXTHREAD       0x5
#define PAYLOAD_MAGIC       0x50554e58u /* "XNUP" */

struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

#define BOOT_LINE_LENGTH 608

/* pexpert/pexpert/arm64/boot.h: virtBase comes first (start.s reads BA_VIRT_BASE, BA_PHYS_BASE). */
struct boot_args {
	uint16_t revision;
	uint16_t version;
	uint64_t virtBase;
	uint64_t physBase;
	uint64_t memSize;
	uint64_t topOfKernelData;
	struct boot_video video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char commandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags;
	uint64_t memSizeActual;
};

_Static_assert(__builtin_offsetof(struct boot_args, virtBase) == 8, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, physBase) == 16, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, video) == 40, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, deviceTreeP) == 96, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, commandLine) == 108, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, bootFlags) == 720, "boot_args");

struct mach_header_64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};

struct load_command {
	uint32_t cmd, cmdsize;
};

struct segment_command_64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};

struct symtab_command {
	uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize;
};

struct nlist_64 {
	uint32_t n_strx;
	uint8_t n_type, n_sect;
	uint16_t n_desc;
	uint64_t n_value;
};

struct payload_header {
	uint32_t magic;
	uint32_t size;
};

struct payload_entry {
	char name[16];
	uint32_t size;
	uint32_t reserved;
};

struct payload_info {
	const uint8_t *kernel;
	uint32_t kernel_size;
	const uint8_t *ramdisk;
	uint32_t ramdisk_size;
	const uint8_t *system;          /* "system": a whole system image in the payload (a RAM boot) */
	uint32_t system_size;
	const uint8_t *firmware[5];     /* "firmware_mcu"/"_bt"/"_wifi"/"firmware_mcupatch": CONNSYS patches */
	uint32_t firmware_size[5];
	const char *kernel_version;     /* kernel.ver (xnuloader/mkpayload.py): the kernel gets it as hakios_kver= */
};

/*
 * The firmware table the kernel reads through consys_fw_pa= (drivers/core/hakios.mtk6785_rompatch.h
 * has the same struct). The loader copies it and the files below the device tree, so they sit in
 * XNU's RAM map below topOfKernelData and phystokv() reaches them.
 */
#define FW_TABLE_MAGIC 0x31574643u /* "CFW1" */
#define FW_TABLE_MAX   5
struct fw_entry {
	uint32_t id, pa, size, reserved;
};
struct fw_table {
	uint32_t magic, count;
	struct fw_entry entry[FW_TABLE_MAX];
};

/* The XNU symbols the loader works with (kernel virtual addresses, 0 if absent). */
struct xnu_syms {
	uint64_t stub_slot, vc_colors, log, log_len, log_ring_at, log_wrapped, panic_str, panic_args, iso_font,
	    msgbufp, cpu_ttep, live, uart_tx_ready, uart_tx_data, uart_rx_ready, uart_putc, uart_putc_options, log_putc,
	    nprocs, tasks_count, initproc, gic_cpu_init,
	    gic_unhandled_count, gic_last_unhandled, gic_active_iar, host_keep, host_keep_len, host_keep_dropped,
	    hk_keep, hk_keep_len, hk_keep_dropped;
};

static struct xnu_syms xsyms; /* of the kernel that was started; kept for when it comes back */
static const uint8_t *xkernel;  /* its Mach-O file, for symbols */
/* XNU's x29, x30, TCR_EL1 and TTBR1_EL1 when it came back (start.S) */
uint64_t xnu_fp[4];
static volatile uint64_t xnu_back __attribute__((aligned(64))); /* set by xnu_returned() */
static struct {
	uint64_t pa, len, reason, code, elr, far;
} return_log __attribute__((aligned(64)));

struct dt_writer {
	uint8_t *base, *cur;
	uint32_t *counts[16];
	int depth;
};

extern char _start[];
extern char chain_stub[], chain_stub_end[];
extern char xnu_return_stub[];
extern void jump_to_kernel(uint64_t entry_pa, uint64_t boot_args_pa);
extern void psci_system_reset(void);
extern int64_t psci_cpu_on(uint64_t mpidr, uint64_t entry, uint64_t context);
extern void watcher_entry(void);
extern void mmu_on(uint64_t l1_table);
extern void dcache_clean_range(uint64_t va, uint64_t len);
extern uint64_t irq_wait(uint64_t until_ticks);

/* set by the IRQ handler in start.S */
uint64_t irq_count, irq_intid;

static uint64_t lk_dtb;

/* ---- small libc (device memory: plain loops, word copies when aligned) ---- */

void *memset(void *dst, int c, size_t n)
{
	uint8_t *d = dst;
	if (c == 0 && !((uintptr_t)d & 7)) {
		for (; n >= 8; n -= 8, d += 8) {
			*(volatile uint64_t *)d = 0;
		}
	}
	while (n--) {
		*(volatile uint8_t *)d++ = (uint8_t)c;
	}
	return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;
	if (!(((uintptr_t)d | (uintptr_t)s) & 7)) {
		for (; n >= 8; n -= 8, d += 8, s += 8) {
			*(volatile uint64_t *)d = *(const volatile uint64_t *)s;
		}
	}
	while (n--) {
		*(volatile uint8_t *)d++ = *(const volatile uint8_t *)s++;
	}
	return dst;
}

size_t strlen(const char *s)
{
	size_t len = 0;
	while (*s++) {
		len++;
	}
	return len;
}

/* 0 when the first n bytes are the same; device memory, so byte by byte. */
static int memcmp_n(const volatile void *a, const void *b, size_t n)
{
	const volatile uint8_t *x = a;
	const uint8_t *y = b;

	for (size_t i = 0; i < n; i++) {
		if (x[i] != y[i]) {
			return 1;
		}
	}
	return 0;
}

int strcmp(const char *s1, const char *s2)
{
	while (*s1 && *s1 == *s2) {
		s1++;
		s2++;
	}
	return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

/* ---- output: screen + ramoops + UART ---- */

static void uart_putc(char c)
{
	uint32_t timeout = 20000;
	while (!(rd32(MT6768_UART_BASE + 0x14) & 0x20) && --timeout) {
	}
	wr32(MT6768_UART_BASE, (uint8_t)c);
}

static void plog_flush(void);
static int plog_eager;          /* probe builds: put every finished line in DRAM at once */

/*
 * The loader's own lines for the watcher's ramoops snapshot. The diagnostic reports print
 * before XNU runs, and the watcher's snapshot replaces the pstore zone with the kernel's
 * log alone; the bytes captured here are written first so the report survives that reset.
 * Only switched on around the CONNSYS reports, and small enough for the loader's BSS gap.
 */
#define KEEP_CAP (16 * 1024)
static char keep_buf[KEEP_CAP];
static unsigned keep_len;
static int keep_on;

#if CONNSYS_EMI_SETUP || CONNSYS_POWER_ON || CONNSYS_AP_DUMP || CONNSYS_AP_CYCLE
static void keep_begin(void)
{
	keep_len = 0;
	keep_on = 1;
}

static void keep_end(void)
{
	keep_on = 0;
}
#endif

static void out_putc(char c)
{
	if (c == '\n') {
		uart_putc('\r');
	}
	uart_putc(c);
	dbg_putc(c);
	if (keep_on && keep_len < KEEP_CAP) {
		keep_buf[keep_len++] = c;
	}
	if (plog_eager && c == '\n') {
		plog_flush();
	}
}

static void out(const char *s)
{
	while (*s) {
		out_putc(*s++);
	}
}

static void out_hex(uint64_t v)
{
	static const char hex[] = "0123456789abcdef";
	int i = 60;
	out("0x");
	while (i > 0 && !((v >> i) & 0xf)) {
		i -= 4;
	}
	for (; i >= 0; i -= 4) {
		out_putc(hex[(v >> i) & 0xf]);
	}
}

/* appends " name=0x..." to the boot line if it still fits; returns the new length. */
static uint32_t
boot_arg_hex(char *line, uint32_t used, const char *name, uint64_t value)
{
	static const char hex[] = "0123456789abcdef";
	char digits[16];
	uint32_t n = 0;
	uint32_t need = 1 + (uint32_t)strlen(name) + 3;

	do {
		digits[n++] = hex[value & 0xf];
		value >>= 4;
	} while (value);
	need += n;
	if (used + need >= BOOT_LINE_LENGTH) {
		return used;
	}
	line[used++] = ' ';
	while (*name) {
		line[used++] = *name++;
	}
	line[used++] = '=';
	line[used++] = '0';
	line[used++] = 'x';
	while (n) {
		line[used++] = digits[--n];
	}
	line[used] = 0;
	return used;
}

static void out_dec(uint64_t v)
{
	char buf[21];
	int n = 0;
	do {
		buf[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n) {
		out_putc(buf[--n]);
	}
}

#include "mtkconnsys.h"         /* Wi-Fi step 1: Android's device tree on CONNSYS, printed (uses out()) */

/* ---- run state ---- */

static void marker_set(uint32_t v)
{
#if MARKER_PA && !NO_MARKER
	for (int i = 0; i < 3; i++) {
		wr32(MARKER_PA + 64 * i, v);
	}
#else
	(void)v;
#endif
}

static uint32_t marker_get(void)
{
#if MARKER_PA && !NO_MARKER
	uint32_t a = rd32(MARKER_PA), b = rd32(MARKER_PA + 64), c = rd32(MARKER_PA + 128);
	return (a == b || a == c) ? a : (b == c ? b : 0);
#else
	return 0;
#endif
}

/* ---- the display ---- */

static uint64_t fb_base;
static uint32_t fb_pitch;
static int fb_layer = -1;      /* which OVL0 layer LK's framebuffer is in, -1: the board's fallback */

/* LK's layer as OVL0 scans it, if it is where LK said; LK's values otherwise. LK on MT6785 leaves
 * the picture in layer 0 or layer 1 depending on the handoff (the begonia port reads both), so
 * both are looked at. */
static void display_find(void)
{
#if BISECT_AT == 11
	trace_tag("D0 display_find entered");
	bisect_park();
#endif
	uint32_t src = rd32(OVL0_BASE + OVL_SRC_CON);
#if BISECT_AT == 12
	trace_tag("D1 SRC_CON read");
	bisect_park();
#endif

	fb_base = LK_FB_BASE;
	fb_pitch = LK_FB_PITCH;
	fb_layer = -1;
	for (int layer = 0; layer < 2; layer++) {
		uint32_t con = rd32(OVL0_BASE + (layer ? OVL_L1_CON : OVL_L0_CON));
		uint32_t pitch = rd32(OVL0_BASE + (layer ? OVL_L1_PITCH : OVL_L0_PITCH)) & 0xffff;
		uint32_t addr = rd32(OVL0_BASE + (layer ? OVL_L1_ADDR : OVL_L0_ADDR));
		uint32_t dim = rd32(OVL0_BASE + (layer ? 0x058 : 0x038));

		if (!(src & (1u << layer)) || !(con & 1)) {
			continue;
		}
		/* LK may place the buffer anywhere in low DRAM; the DTBO's fb_base_l is not it. */
		if (addr < 0x40000000u || addr >= 0x80000000u) {
			continue;
		}
		if (pitch < PANEL_W * 4 || pitch > PANEL_W * 4 + 256) {
			continue;
		}
		fb_base = addr;
		fb_pitch = pitch;
		fb_layer = layer;
		out("OVL0 layer ");
		out_dec((uint32_t)layer);
		out(" scans ");
		out_hex(addr);
		out(", pitch ");
		out_dec(pitch);
		out(", dim ");
		out_hex(dim);
		out("\n");
		break;
	}
	if (fb_layer < 0) {
		out("OVL0: LK's layer not where it was expected; using the board's framebuffer ");
		out_hex(fb_base);
		out(", pitch ");
		out_dec(fb_pitch);
		out("\n");
	}
}

/* Opaque pixels only from here on: XNU's console writes alpha 0. */
static void display_alpha_off(void)
{
	int layer = fb_layer >= 0 ? fb_layer : 0;
	uint32_t at = layer ? OVL_L1_CON : OVL_L0_CON;
	uint32_t con = rd32(OVL0_BASE + at);

	wr32(OVL0_BASE + at, con & ~(1u << 8));
	out("OVL0 L");
	out_dec((uint32_t)layer);
	out("_CON ");
	out_hex(con);
	out(" -> ");
	out_hex(rd32(OVL0_BASE + at));

#if BOARD_DISPLAY_DROP_EXTRA_LAYERS
	/*
	 * LK composes extra layers: on the X6826B layer 3 is its own overlay with the warning it
	 * prints on an unlocked phone ("Orange State: ..."), from a buffer of its own. Nothing of
	 * iOS writes to that buffer, so the words stayed on top of the home screen. Leave only the
	 * layer the framebuffer is in.
	 */
	uint32_t src = rd32(OVL0_BASE + OVL_SRC_CON);

	wr32(OVL0_BASE + OVL_SRC_CON, src & (1u << layer));
	out(", SRC_CON ");
	out_hex(src);
	out(" -> ");
	out_hex(rd32(OVL0_BASE + OVL_SRC_CON));
#endif
#if BOARD_DISPLAY_MUTEX
	wr32(DISP_MUTEX_EN, 1);
	wr32(DISP_MUTEX_RUN, 1);
#endif
	out("\n");
}

/* ---- payload and the kernel's symbols ---- */

static const struct payload_header *payload_find(void)
{
	const volatile uint64_t *hdr = (const volatile uint64_t *)_start;
	uint64_t off = hdr[6]; /* res3 */
	const struct payload_header *ph = (const struct payload_header *)((uint64_t)_start + off);

	if (off == 0 || (off & 15) || ph->magic != PAYLOAD_MAGIC) {
		return NULL;
	}
	return ph;
}

static const char *const firmware_names[5] = {
	"firmware_mcu", "firmware_bt", "firmware_wifi", "firmware_mcupatch", "firmware_wlanram"
};

static int parse_payload(struct payload_info *pi)
{
	const struct payload_header *ph = payload_find();

	memset(pi, 0, sizeof(*pi));
	if (!ph) {
		return 0;
	}
	const uint8_t *p = (const uint8_t *)(ph + 1), *pend = p + ph->size;
	while (p + sizeof(struct payload_entry) <= pend) {
		const struct payload_entry *e = (const struct payload_entry *)p;
		if (e->name[0] == 0) {
			break;
		}
		if (strcmp(e->name, "kernel") == 0) {
			pi->kernel = p + sizeof(*e);
			pi->kernel_size = e->size;
		} else if (strcmp(e->name, "ramdisk") == 0) {
			pi->ramdisk = p + sizeof(*e);
			pi->ramdisk_size = e->size;
		} else if (strcmp(e->name, "system") == 0) {
			pi->system = p + sizeof(*e);
			pi->system_size = e->size;
		} else if (strcmp(e->name, "kernel.ver") == 0 && e->size > 1) {
			pi->kernel_version = (const char *)(p + sizeof(*e));
		} else {
			for (unsigned i = 0; i < 5; i++) {
				if (strcmp(e->name, firmware_names[i]) == 0) {
					pi->firmware[i] = p + sizeof(*e);
					pi->firmware_size[i] = e->size;
				}
			}
		}
		p += sizeof(*e) + ((e->size + 15) & ~15u);
	}
	return pi->kernel != NULL && ((const struct mach_header_64 *)pi->kernel)->magic == MH_MAGIC_64;
}

/* ---- firmware that rides in the staged boot image ---- */

/*
 * The CONNSYS ROM patches are too large for the decompressed kernel: this LK stops starting an
 * image whose blob passes a limit that the bisect image (59,813,424 bytes) already sits close to.
 * chainboot.py therefore puts them after the boot image's dtb section and makes dtb_size cover
 * them. LK reads g_bimg_sz bytes into SCRATCH_ADDR (target/k85v1_64/rules.mk: 0x4E000000) and
 * copies only fdt_totalsize of the dtb to tags_addr (boot_info.c:196), so the table is still in
 * the staged image when this program runs.
 */
#define BOOTIMG_STAGED_PA   0x4e000000ull
#define FW_BOOTIMG_MAGIC    0x32574643u /* "CFW2" */

static uint32_t ld32(const void *p)
{
	return *(const volatile uint32_t *)p;
}

static void firmware_from_bootimg(struct payload_info *pi)
{
	const uint8_t *b = (const uint8_t *)(uintptr_t)BOOTIMG_STAGED_PA;
	const uint32_t page = ld32(b + 36), hver = ld32(b + 40);
	uint64_t off;
	uint32_t dtb_size;

	if (memcmp_n(b, "ANDROID!", 8) != 0) {
		out("firmware: no boot image at ");
		out_hex(BOOTIMG_STAGED_PA);
		out("\n");
		return;
	}
	if (hver < 2 || page < 512 || (page & (page - 1))) {
		out("firmware: staged boot image is not header v2, or its page size is odd\n");
		return;
	}
#define FW_PAGES(n) (((uint64_t)(n) + page - 1) & ~(uint64_t)(page - 1))
	off = page + FW_PAGES(ld32(b + 8)) + FW_PAGES(ld32(b + 16)) + FW_PAGES(ld32(b + 24)) +
	    FW_PAGES(ld32(b + 1632));
#undef FW_PAGES
	dtb_size = ld32(b + 1648);
	for (uint64_t p = 0; dtb_size && p + 16 <= dtb_size; p += page) {
		const uint8_t *t = b + off + p;
		uint32_t count, total;

		if (ld32(t) != FW_BOOTIMG_MAGIC) {
			continue;
		}
		count = ld32(t + 4);
		total = ld32(t + 8);
		if (count == 0 || count > 5 || total > dtb_size - p || total < 16 + 16 * count) {
			continue;
		}
		out("firmware: boot image table at ");
		out_hex((uint64_t)(uintptr_t)t);
		out("\n");
		for (uint32_t i = 0; i < count; i++) {
			const uint32_t id = ld32(t + 16 + 16 * i);
			const uint32_t eoff = ld32(t + 20 + 16 * i);
			const uint32_t size = ld32(t + 24 + 16 * i);

			if (id < 1 || id > 5 || size <= 48 || eoff > total || size > total - eoff) {
				out("firmware: one boot image entry is malformed, skipped\n");
				continue;
			}
			if (pi->firmware[id - 1]) {
				continue;       /* the payload's own entry wins */
			}
			pi->firmware[id - 1] = t + eoff;
			pi->firmware_size[id - 1] = size;
			out("firmware: ");
			out(firmware_names[id - 1]);
			out(" ");
			out_dec(size);
			out(" B from the boot image\n");
		}
		return;
	}
	out("firmware: the staged boot image has no CFW2 table in its dtb section\n");
}

static void find_syms(const uint8_t *kernel, struct xnu_syms *s)
{
	/* in the order of struct xnu_syms: the loop below fills it field by field */
	static const char *const names[] = {
		"_loader_stub_slot", "_vc_colors", "_loader_log", "_loader_log_len", "_loader_log_ring_at",
		"_loader_log_wrapped", "_debugger_panic_str", "_debugger_panic_args", "_iso_font",
		"_msgbufp", "_cpu_ttep", "_loader_live",
		"_vmapple_uart_transmit_ready", "_vmapple_uart_transmit_data",
		"_vmapple_uart_receive_ready", "_uart_putc", "_uart_putc_options", "_loader_log_putc",
		"_nprocs", "_tasks_count", "_initproc", "_gic_v3_irq_cpu_init",
		"_gic_unhandled_count", "_gic_last_unhandled", "_gic_active_iar",
		"_redwood_host_keep", "_redwood_host_keep_len", "_redwood_host_keep_dropped",
		/* (the same in a kernel of the common tree, hakios-xnu-kernel's mtk/mt6768/drivers/gpu/hakios.mali.c) */
		"_hakios_host_keep", "_hakios_host_keep_len", "_hakios_host_keep_dropped",
	};
	_Static_assert(sizeof(struct xnu_syms) == sizeof(names), "every field needs its name, in order");
	uint64_t *slots = (uint64_t *)s;
	const struct mach_header_64 *mh = (const struct mach_header_64 *)kernel;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	const struct symtab_command *st = NULL;

	memset(s, 0, sizeof(*s));
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SYMTAB) {
			st = (const void *)lc;
		}
	}
	if (!st) {
		return;
	}
	const struct nlist_64 *sym = (const struct nlist_64 *)(kernel + st->symoff);
	const char *strs = (const char *)(kernel + st->stroff);
	for (uint32_t i = 0; i < st->nsyms; i++) {
		const char *n = strs + sym[i].n_strx;
		if (n[0] != '_' || (n[1] != 'l' && n[1] != 'v' && n[1] != 'd' && n[1] != 'i' && n[1] != 'm' && n[1] != 'c' && n[1] != 'g' && n[1] != 'n' && n[1] != 't' && n[1] != 'r' && n[1] != 'h')) {
			continue;
		}
		for (unsigned k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
			if (!slots[k] && strcmp(n, names[k]) == 0) {
				slots[k] = sym[i].n_value;
			}
		}
	}
}

static uint64_t kva_to_pa(uint64_t va)
{
	return va + XNU_SLIDE;
}


/* ---- the system image, on the flash ---- */

/*
 * userland/system.packfs is the root XNU mounts (md0), 2.8 GB of it: too large for a boot image,
 * so it lives in its own partition (tools/gpt-carve.py made "xnusys" out of the end of userdata)
 * and is read into DRAM here. The payload's small root.packfs stays the second disk (md1).
 */
static uint8_t gpt_entries[128 * 128] __attribute__((aligned(16)));
static uint8_t sector_buf[512] __attribute__((aligned(16)));

/* The partition's first block and length, by the name in the GPT. */
static int gpt_find(const char *name, uint64_t *lba, uint64_t *blocks)
{
	if (!msdc_read(1, 1, sector_buf)) {
		return 0;
	}
	if (memcmp_n(sector_buf, "EFI PART", 8)) {
		return 0;
	}
	uint64_t ent_lba = *(volatile uint64_t *)(sector_buf + 72);
	uint32_t count = *(volatile uint32_t *)(sector_buf + 80);
	uint32_t size = *(volatile uint32_t *)(sector_buf + 84);

	if (count > 128 || size != 128) {
		return 0;
	}
	if (!msdc_read(ent_lba, count * size / 512, gpt_entries)) {
		return 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = gpt_entries + i * size;
		int same = 1;

		for (int k = 0; same && name[k - (k ? 0 : 0)] != 0; k++) {
			same = e[56 + 2 * k] == (uint8_t)name[k] && e[57 + 2 * k] == 0;
		}
		if (same && e[56 + 2 * (int)strlen(name)] == 0) {
			uint64_t first = *(const volatile uint64_t *)(e + 32);
			uint64_t last = *(const volatile uint64_t *)(e + 40);
			if (first == 0 || last < first) {
				return 0;
			}
			*lba = first;
			*blocks = last - first + 1;
			return 1;
		}
	}
	return 0;
}

/* Reads the image into SYSTEM_PA; returns its length, 0 if there is none to read. */
static uint64_t load_system_image(void)
{
	uint64_t lba, blocks, size = 0, done = 0, t0 = dbg_ticks(), f = dbg_freq();

	if (!gpt_find(SYSTEM_PART, &lba, &blocks)) {
		out("no " SYSTEM_PART " partition on the flash (or the GPT could not be read)\n");
		return 0;
	}
	out(SYSTEM_PART " at block ");
	out_hex(lba);
	out(", ");
	out_dec(blocks / 2048);
	out(" MB\n");

	/*
	 * APFS: a container's superblock is at its first block -- "NXSB" at offset 32, then the
	 * block size and how many blocks it has. An image may hold several containers back to
	 * back (the cryptexes come that way), so follow them until one does not begin with NXSB.
	 */
	for (uint64_t at = 0;;) {
		if (!msdc_read(lba + at / 512, 1, sector_buf)) {
			out("cannot read it: ");
			out(msdc_last.what);
			out("\n");
			return 0;
		}
		if (*(volatile uint32_t *)(sector_buf + 32) != 0x4253584eu) { /* "NXSB" */
			break;
		}
		uint32_t bs = *(volatile uint32_t *)(sector_buf + 36);
		uint64_t count = *(volatile uint64_t *)(sector_buf + 40);

		if (bs < 512 || bs > 65536 || count == 0 || count > blocks) {
			out("the APFS container at ");
			out_dec(at / 1024 / 1024);
			out(" MB says ");
			out_dec(count);
			out(" blocks of ");
			out_dec(bs);
			out(": that cannot be\n");
			return 0;
		}
		at += count * bs;
		size = at;
		if (at >= blocks * 512) {
			break;
		}
	}
	if (size == 0) {
		out("no APFS container there (write userland/system.apfs to it)\n");
		return 0;
	}
	out("APFS: ");
	out_dec(size / 1024 / 1024);
	out(" MB\n");
	if (SYSTEM_MAX_MB && size > (uint64_t)SYSTEM_MAX_MB * 1024 * 1024) {
		size = (uint64_t)SYSTEM_MAX_MB * 1024 * 1024;
		out("(only the first ");
		out_dec(SYSTEM_MAX_MB);
		out(" MB of it, as built)\n");
	}

	out("reading ");
	out_dec(size / 1024 / 1024);
	out(" MB into ");
	out_hex(SYSTEM_PA);
	out(": ");
	uint32_t last_shown = 0;
	while (done < size) {
		uint64_t left = (size - done + 511) / 512;
		uint32_t n = left > 4096 ? 4096 : (uint32_t)left;   /* 2 MB at a time */

		if (!msdc_read(lba + done / 512, n, (void *)(SYSTEM_PA + done))) {
			out("\nfailed at ");
			out_dec(done / 1024 / 1024);
			out(" MB: ");
			out(msdc_last.what);
			out(" status ");
			out_hex(msdc_last.status);
			out("\n");
			return 0;
		}
		done += (uint64_t)n * 512;
		uint32_t pct = (uint32_t)(done * 100 / size);
		if (pct >= last_shown + 10) {
			last_shown = pct - pct % 10;
			out_dec(last_shown);
			out("% ");
		}
	}
	uint64_t ms = (dbg_ticks() - t0) * 1000 / f;
	out("done in ");
	out_dec(ms / 1000);
	out(" s (");
	out_dec(size / 1024 / (ms ? ms : 1) * 1000 / 1024);
	out(" MB/s)\n");
	return size;
}

/* ---- device tree for XNU ---- */

static void dt_prop(struct dt_writer *w, const char *name, const void *data, uint32_t len)
{
	memset(w->cur, 0, 32);
	memcpy(w->cur, name, strlen(name));
	*(volatile uint32_t *)(w->cur + 32) = len;
	memset(w->cur + 36, 0, (len + 3) & ~3u);
	memcpy(w->cur + 36, data, len);
	w->cur += 36 + ((len + 3) & ~3u);
	w->counts[w->depth - 1][0]++;
}

static void dt_prop_str(struct dt_writer *w, const char *name, const char *value)
{
	dt_prop(w, name, value, (uint32_t)strlen(value) + 1);
}

static void dt_prop_u32(struct dt_writer *w, const char *name, uint32_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

static void dt_prop_u64(struct dt_writer *w, const char *name, uint64_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

static void dt_prop_padded(struct dt_writer *w, const char *name, const char *value, uint32_t size)
{
	uint8_t field[64];
	memset(field, 0, sizeof(field));
	memcpy(field, value, strlen(value));
	dt_prop(w, name, field, size);
}

static void dt_begin(struct dt_writer *w, const char *name)
{
	if (w->depth > 0) {
		w->counts[w->depth - 1][1]++;
	}
	w->counts[w->depth++] = (uint32_t *)w->cur;
	memset(w->cur, 0, 8);
	w->cur += 8;
	dt_prop_str(w, "name", name);
}

static void dt_end(struct dt_writer *w)
{
	w->depth--;
}


/* What the iPhone's own device tree says (model, compatible, product ...), from xnuloader. */
static void dt_identity(struct dt_writer *w, const struct identity_prop *props, uint32_t count, const unsigned char *data)
{
	for (uint32_t i = 0; i < count; i++) {
		/* the panel is sRGB, not the iPhone X's P3 (see xnuloader/loader.c) */
		if (strcmp(props[i].name, "artwork-display-gamut") == 0) {
			dt_prop(w, props[i].name, "sRGB", 5);
			continue;
		}
		/*
		 * The screen class iOS lays itself out for. The identity was generated with the panel's
		 * own height here, 1640, which no iPhone has: iOS takes an unknown class for a phone
		 * with a home button, and the Control Centre came up from the bottom edge as on an
		 * iPhone 8. The display driver reports the iPhone X's 1125 x 2436 whatever the panel,
		 * so the class has to be the iPhone X's too.
		 */
		if (strcmp(props[i].name, "artwork-device-subtype") == 0) {
			static const uint32_t subtype = 2436;

			dt_prop(w, props[i].name, &subtype, sizeof(subtype));
			continue;
		}
		dt_prop(w, props[i].name, data + props[i].offset, props[i].length);
	}
}

/* An empty NVRAM image in CHRP format (iokit/Kernel/IONVRAMCHRPHandler.cpp): IOKit needs one. */
#define NVRAM_BANK_SIZE 0x2000u
static uint8_t nvram_image[NVRAM_BANK_SIZE];

static void nvram_chrp_header(uint8_t *h, uint8_t sig, uint32_t bytes, const char *name)
{
	uint16_t blocks = (uint16_t)(bytes / 16), sum;

	memset(h, 0, 16);
	h[0] = sig;
	h[2] = (uint8_t)blocks;
	h[3] = (uint8_t)(blocks >> 8);
	memcpy(h + 4, name, strlen(name));
	sum = h[0];
	for (int i = 2; i < 16; i++) {
		sum += h[i];
	}
	while (sum > 0xff) {
		sum = (sum & 0xff) + (sum >> 8);
	}
	h[1] = (uint8_t)sum;
}

static void build_nvram_image(uint8_t *image)
{
	uint32_t lo = 1, hi = 0, generation = 1;

	memset(image, 0, NVRAM_BANK_SIZE);
	nvram_chrp_header(image, 0x5a, 0x20, "nvram");
	nvram_chrp_header(image + 0x20, 0x70, NVRAM_BANK_SIZE - 0x20, "common");
	memcpy(image + 20, &generation, 4);
	for (uint32_t i = 20; i < NVRAM_BANK_SIZE; i++) {
		lo = (lo + image[i]) % 65521;
		hi = (hi + lo) % 65521;
	}
	uint32_t adler = (hi << 16) | lo;
	memcpy(image + 16, &adler, 4);
}

/* Panic log region (the device tree's "pram"): DRAM outside XNU's window, kept across a reset.
 * The address is the board's (board.h); size 0 = no node and no zeroing of unclaimed DRAM. */

/* As xnuloader/loader.c builds it for x6826b, minus what needs UEFI. */
static uint32_t build_device_tree(uint64_t dt_pa, uint64_t rd_pa, uint64_t rd_size,
    uint64_t sys_pa, uint64_t sys_size)
{
	struct dt_writer w = { .base = (uint8_t *)dt_pa, .cur = (uint8_t *)dt_pa, .depth = 0 };
	uint64_t cntfrq = dbg_freq();
	uint8_t seed[64];

	for (unsigned i = 0; i < sizeof(seed); i++) {
		seed[i] = (uint8_t)(dbg_ticks() >> (i & 7)) ^ (uint8_t)(i * 37);
	}

	dt_begin(&w, "device-tree");
	dt_identity(&w, identity_root, sizeof(identity_root) / sizeof(identity_root[0]), identity_root_data);
	dt_prop_str(&w, "platform-name", "t8015");
	dt_prop_padded(&w, "serial-number", XNU_SERIAL, 32);
	dt_prop_padded(&w, "mlb-serial-number", XNU_SERIAL "MLB", 32);
	dt_prop_padded(&w, "model-number", "MQAC2", 32);
	dt_prop_padded(&w, "region-info", "LL/A", 32);
	dt_prop_padded(&w, "regulatory-model-number", "A1865", 32);
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "chosen");
	dt_prop_str(&w, "darwin-board", BOARD_DARWIN_BOARD);
	dt_prop(&w, "random-seed", seed, sizeof(seed));
	dt_prop_u64(&w, "dram-base", XNU_PHYS_BASE);
	dt_prop_u64(&w, "dram-size", XNU_MEM_SIZE);
	dt_prop_u32(&w, "debug-enabled", 1);
	dt_prop_u32(&w, "display-scale", BOARD_DISPLAY_SCALE);
	dt_prop_u32(&w, "display-rotation", 0);
	dt_prop_str(&w, "psci-method", "smc");
	static const uint8_t wifi_address[6] = { 0x02, 0x52, 0x44, 0x57, 0x00, 0x01 };
	static const uint8_t bluetooth_address[6] = { 0x02, 0x52, 0x44, 0x57, 0x00, 0x02 };
	static const uint8_t manifest_hash[48] = { 0x72, 0x65, 0x64, 0x77, 0x6f, 0x6f, 0x64 };
	static const uint8_t no_behavior[16];
	dt_prop_u64(&w, "unique-chip-id", 0x000052445730001ULL);
	dt_prop_u32(&w, "chip-id", 0x8015);
	dt_prop_u32(&w, "board-id", 0x06);
	dt_prop(&w, "mac-address-wifi0", wifi_address, sizeof(wifi_address));
	dt_prop(&w, "mac-address-bluetooth0", bluetooth_address, sizeof(bluetooth_address));
	dt_prop(&w, "boot-manifest-hash", manifest_hash, sizeof(manifest_hash));
	dt_prop(&w, "software-behavior", no_behavior, sizeof(no_behavior));
	dt_prop_str(&w, "firmware-version", "iBoot-8422.100.650");
	dt_prop_u32(&w, "certificate-production-status", 1);
	dt_prop_u32(&w, "certificate-security-mode", 1);
	dt_prop_u32(&w, "effective-production-status-ap", 1);
	dt_prop_u32(&w, "effective-security-mode-ap", 1);
	dt_prop_u32(&w, "secure-boot", 1);
	dt_prop_u32(&w, "production-cert", 1);
	dt_prop_u32(&w, "development-cert", 0);
#if PANIC_LOG_SIZE
	dt_prop_u32(&w, "embedded-panic-log-size", PANIC_LOG_SIZE);
#endif
	build_nvram_image(nvram_image);
	dt_prop_u32(&w, "nvram-bank-size", NVRAM_BANK_SIZE);
	dt_prop_u32(&w, "nvram-bank-count", 1);
	dt_prop_u32(&w, "nvram-current-bank", 0);
	dt_prop(&w, "nvram-proxy-data", nvram_image, sizeof(nvram_image));
	/*
	 * "RAMDisk" becomes /dev/md0, which is the root; "RAMDisk1" becomes /dev/md1. With the big
	 * system image present it is the root, and the payload's small one is the second disk --
	 * the same way round as xnuloader has it.
	 */
	dt_begin(&w, "memory-map");
	if (sys_size != 0) {
		uint64_t sys_reg[2] = { sys_pa, sys_size };
		dt_prop(&w, "RAMDisk", sys_reg, sizeof(sys_reg));
		if (rd_size != 0) {
			uint64_t rd_reg[2] = { rd_pa, rd_size };
			dt_prop(&w, "RAMDisk1", rd_reg, sizeof(rd_reg));
		}
	} else if (rd_size != 0) {
		uint64_t rd_reg[2] = { rd_pa, rd_size };
		/* (as md1 with the root on the flash -- eMMC or UFS -- which is where stage0 mounts it) */
		dt_prop(&w, (XNU_ROOT_EMMC || XNU_ROOT_UFS) ? "RAMDisk1" : "RAMDisk", rd_reg, sizeof(rd_reg));
	}
	dt_end(&w);
	dt_end(&w);

	dt_begin(&w, "defaults");
	dt_prop_u32(&w, "kern.vm_compressor", 2);
	dt_end(&w);

	dt_begin(&w, "product");
	dt_identity(&w, identity_product, sizeof(identity_product) / sizeof(identity_product[0]), identity_product_data);
	dt_begin(&w, "haptics");
	dt_identity(&w, identity_haptics, sizeof(identity_haptics) / sizeof(identity_haptics[0]), identity_haptics_data);
	dt_end(&w);
	dt_end(&w);

	dt_begin(&w, "options");
	dt_end(&w);

#if PANIC_LOG_SIZE
	uint64_t pram_reg[2] = { PANIC_LOG_BASE, PANIC_LOG_SIZE };
	memset((void *)PANIC_LOG_BASE, 0, PANIC_LOG_SIZE);
	dt_begin(&w, "pram");
	dt_prop(&w, "reg", pram_reg, sizeof(pram_reg));
	dt_end(&w);
#endif

	dt_begin(&w, "cpus");
	for (int i = 0; i < XNU_CORES; i++) {
		char name[5] = { 'c', 'p', 'u', (char)('0' + i), 0 };
		int core = core_order[i];

		dt_begin(&w, name);
		dt_prop_str(&w, "device_type", "cpu");
		dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
		dt_prop_u32(&w, "reg", (uint32_t)(core << 8));
		dt_prop_u32(&w, "cpu-id", (uint32_t)i);
		dt_prop_u64(&w, "timebase-frequency", cntfrq);
		dt_prop_u64(&w, "fixed-frequency", cntfrq);
		dt_prop_u64(&w, "clock-frequency", 1800000000ULL);
		dt_prop_u64(&w, "bus-frequency", 100000000ULL);
		dt_prop_u64(&w, "memory-frequency", 100000000ULL);
		dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
		if (core < 6) { /* cores 0-5 are the Cortex-A55s, 6 and 7 the A75s */
			dt_prop_u32(&w, "small-core", 1);
		}
		dt_end(&w);
	}
	dt_end(&w);

	dt_begin(&w, "arm-io");
	dt_prop_str(&w, "device_type", "x6826b");
	uint64_t ranges[3] = { 0, 0x0c000000, 0x14000000 };
	dt_prop(&w, "ranges", ranges, sizeof(ranges));
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "gic");
	dt_prop_str(&w, "device_type", "interrupt-controller");
	dt_prop_str(&w, "compatible", "arm,gic-v3");
	uint64_t gic_reg[4] = { 0x0c000000 - 0x0c000000, 0x10000, 0x0c040000 - 0x0c000000, 0x100000 };
	dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	dt_end(&w);

	/* The console the kernel is told about; its driver is patched in run_xnu(). */
	dt_begin(&w, "uart0");
	dt_prop_str(&w, "device_type", "uart");
	dt_prop_str(&w, "compatible", "mediatek,mt6577-uart");
	uint64_t uart_reg[2] = { 0x11002000 - 0x0c000000, 0x1000 };
	dt_prop(&w, "reg", uart_reg, sizeof(uart_reg));
	dt_prop_u32(&w, "boot-console", 1);
	dt_end(&w);

	dt_end(&w);
	dt_end(&w);
	return (uint32_t)(w.cur - w.base);
}

/* ---- leaving: Android, or a reset ---- */

static void __attribute__((noreturn)) reset_board(void)
{
	psci_system_reset();
	wdt_reset();
}

#if TOUCH_PROBE && BOARD_TOUCH_TCM
static void touch_hand_back(void);
#endif

static void __attribute__((noreturn)) chain_android(void)
{
	const volatile uint64_t *hdr = (const volatile uint64_t *)_start;
	const volatile uint32_t *img = (const volatile uint32_t *)((uint64_t)_start + CHAIN_OFFSET);
	uint64_t image_size = (hdr[5] + 7) & ~7ULL; /* res2 */

	/* An epoch image is single-shot even if the post-reset Android chain fails and LK retries B. */
	if (!XNU_IMAGE_EPOCH) {
		marker_set(0);
	}
	if (image_size == 0 || img[14] != 0x644d5241u) { /* "ARM\x64" */
		out("no Android kernel in this image: reset\n");
		dbg_delay_ms(3000);
		reset_board();
	}
#if TOUCH_PROBE && BOARD_TOUCH_TCM
	touch_hand_back();
#endif
	if (XNU_IMAGE_EPOCH || XNU_RETURN_VIA_WATCHER) {
		dbg_puts("starting Android\n");
		plog_flush();
	} else {
		out("starting Android\n");
	}

	volatile uint32_t *dst = (volatile uint32_t *)CHAIN_STUB_PA;
	const volatile uint32_t *src = (const volatile uint32_t *)chain_stub;
	for (uint64_t i = 0; i < (uint64_t)(chain_stub_end - chain_stub) / 4; i++) {
		dst[i] = src[i];
	}
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	void (*stub)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = (void *)CHAIN_STUB_PA;
	stub(lk_dtb, KERNEL_PA, (uint64_t)img, image_size, KERNEL_PA);
	__builtin_unreachable();
}

void loader_fault(uint64_t vec, uint64_t esr, uint64_t elr, uint64_t far)
{
#if TRACE_TAGS
	uint64_t screen = fbc.base;
	fbc.base = 0;
	trace_tag("PF loader_fault");
	dbg_puts("vector 0x");
	dbg_hex(vec, 4);
	dbg_puts(" ESR 0x");
	dbg_hex(esr, 16);
	dbg_puts(" ELR 0x");
	dbg_hex(elr, 16);
	dbg_puts(" FAR 0x");
	dbg_hex(far, 16);
	dbg_puts("\n");
	plog_flush();
	fbc.base = screen;
#endif
	fbc.fg = 0xffff4040u;
	out("\n*** loader fault: vector ");
	out_hex(vec);
	out(" ESR ");
	out_hex(esr);
	out(" ELR ");
	out_hex(elr);
	out(" FAR ");
	out_hex(far);
	out("\n");
	dbg_delay_ms(5000);
	chain_android();
}

/* ---- XNU's log into ramoops ---- */

struct span {
	const volatile char *p;
	uint64_t n;
};

#if RAMOOPS_CONSOLE
/* Append spans (in order) to the ramoops console: all of it if it fits, else its start and
 * as much of its end as there is room for. */
static void save_log(const struct span *sp, int nsp)
{
	uint64_t total = 0, room, head, tail, skip_to, at = 0;

	for (int i = 0; i < nsp; i++) {
		total += sp[i].n;
	}
	room = PLOG_CAP - PLOG_HDR->size;
	room = room > 1024 ? room - 1024 : 0;
	head = total <= room ? total : room / 4;
	tail = total <= room ? 0 : room - head;
	skip_to = total - tail;

	uint64_t fb = fbc.base;
	fbc.base = 0; /* the screen gets the tail, separately */
	for (int i = 0; i < nsp; i++) {
		for (uint64_t k = 0; k < sp[i].n; k++, at++) {
			if (at < head || at >= skip_to) {
				char c = sp[i].p[k];
				plog_putc(c ? c : ' ');
			} else if (at == head) {
				dbg_puts("\n\n[... ");
				dbg_dec(skip_to - head);
				dbg_puts(" bytes of the XNU log left out here ...]\n\n");
			}
		}
	}
	plog_putc('\n');
	fbc.base = fb;
}
#else
/*
 * No pstore zone on this board (yet): the screen is the only place for the log. Show the last
 * `lines` lines of the spans, as show_log_tail() would have shown from ramoops.
 */
#define SAVE_LOG_LINES 40
static void save_log(const struct span *sp, int nsp)
{
	uint64_t total = 0, from = 0, at = 0;
	uint32_t lines = 0;

	if (!fbc.base) {
		return;
	}
	for (int i = 0; i < nsp; i++) {
		total += sp[i].n;
	}
	from = total;
	for (int i = nsp - 1; i >= 0 && lines < SAVE_LOG_LINES; i--) {
		for (uint64_t k = sp[i].n; k > 0 && lines < SAVE_LOG_LINES; k--) {
			if (sp[i].p[k - 1] == '\n') {
				lines++;
			}
			from--;
		}
	}
	fbc.x = 0;
	fbc.scale = 1;
	for (int i = 0; i < nsp; i++) {
		for (uint64_t k = 0; k < sp[i].n; k++, at++) {
			if (at >= from) {
				dbg_putc(sp[i].p[k] ? sp[i].p[k] : ' ');
			}
		}
	}
	dbg_putc('\n');
}
#endif

/*
 * The kernel's lines for the host (kern.redwood.host_keep, bsd/dev/redwood_mali.c) into ramoops' pmsg
 * zone, whole: Android shows them as /sys/fs/pstore/pmsg-ramoops-0, and tools/xnu-cycle.sh appends them
 * to the run's log. Called on each way back from XNU, after the boot request in that zone was taken.
 */
static void save_host_keep(const struct xnu_syms *s)
{
#if RAMOOPS_PMSG
	static const char head[] = "=== kept for the host by the kernel: ";
	volatile struct ramoops_hdr *h = (volatile struct ramoops_hdr *)RAMOOPS_PMSG;
	volatile char *d = (volatile char *)(RAMOOPS_PMSG + sizeof(struct ramoops_hdr));
	uint32_t cap = RAMOOPS_PMSG_SIZE - sizeof(struct ramoops_hdr), at = 0, len, dropped;
	char num[12];
	int n;

	uint64_t keep_va = s->host_keep ? s->host_keep : s->hk_keep;
	uint64_t len_va = s->host_keep ? s->host_keep_len : s->hk_keep_len;
	uint64_t dropped_va = s->host_keep ? s->host_keep_dropped : s->hk_keep_dropped;

	if (!keep_va || !len_va) {
		return;
	}
	len = rd32(kva_to_pa(len_va));
	dropped = dropped_va ? rd32(kva_to_pa(dropped_va)) : 0;
	for (const char *c = head; *c; c++) {
		d[at++] = *c;
	}
	for (int part = 0; part < 2; part++) {
		uint32_t v = part ? dropped : len;
		n = 0;
		do {
			num[n++] = (char)('0' + v % 10);
			v /= 10;
		} while (v);
		while (n) {
			d[at++] = num[--n];
		}
		const char *tail = part ? " dropped) ===\n" : " bytes (";
		for (const char *c = tail; *c; c++) {
			d[at++] = *c;
		}
	}
	const volatile char *keep = (const volatile char *)kva_to_pa(keep_va);
	for (uint32_t i = 0; i < len && at < cap; i++) {
		d[at++] = keep[i];
	}
	h->sig = RAMOOPS_SIG;
	h->start = at;          /* not wrapped: Linux takes data[start..size) then data[0..start) */
	h->size = at;
	dcache_clean_range(RAMOOPS_PMSG, RAMOOPS_PMSG_SIZE);
	dbg_puts("host_keep: ");
	dbg_dec(len);
	dbg_puts(" bytes into pmsg, ");
	dbg_dec(dropped);
	dbg_puts(" lines dropped\n");
#else
	(void)s;
#endif
}

/* The last lines of what is in ramoops, on the lower part of the screen. */
static void show_log_tail(uint32_t lines)
{
#if RAMOOPS_CONSOLE
	uint32_t size = PLOG_HDR->size, start = PLOG_HDR->start, n = 0;
	uint32_t top = PANEL_H - (lines + 1) * 16;
	uint64_t i;

	if (!fbc.base || size == 0 || size != start) { /* only a log that has not wrapped */
		return;
	}
	for (i = size; i > 0 && n <= lines; i--) {
		n += PLOG_DATA[i - 1] == '\n';
	}
	fb_rect(0, top - 4, PANEL_W, PANEL_H - top + 4, 0xff000000u);
	fb_rect(0, top - 4, PANEL_W, 2, 0xffff3030u);
	fbc.top = fbc.y = top;
	fbc.x = 0;
	fbc.scale = 1;
	for (; i < size; i++) {
		fbcon_putc(PLOG_DATA[i]);
	}
#else
	(void)lines;    /* save_log() has already put the tail on the screen */
#endif
}

/*
 * A kernel virtual address to physical through XNU's own page tables (TTBR1_EL1; 4K or 16K
 * granule), as they were when it came back. 0 if not mapped.
 */
static uint64_t xnu_va_to_pa(uint64_t va)
{
	uint64_t tcr = xnu_fp[2], ttbr1 = xnu_fp[3];
	uint32_t t1sz = (tcr >> 16) & 0x3f, tg1 = (tcr >> 30) & 3;
	uint32_t g = tg1 == 2 ? 12 : tg1 == 1 ? 14 : 0;
	if (!g || t1sz < 16) {
		return 0;
	}
	uint32_t vabits = 64 - t1sz, per = g - 3;
	uint32_t levels = (vabits - g + per - 1) / per;
	uint64_t table = ttbr1 & 0x0000fffffffffffeULL & ~((1ULL << g) - 1);
	for (uint32_t l = 0; l < levels; l++) {
		uint32_t shift = g + per * (levels - 1 - l);
		uint64_t idx = (va >> shift) & ((1ULL << per) - 1);
		if (l == 0) {
			idx &= (1ULL << (vabits - shift)) - 1;
		}
		uint64_t d = *(volatile uint64_t *)(table + idx * 8);
		if (!(d & 1)) {
			return 0;
		}
		uint64_t oa = d & 0x0000ffffffffffffULL & ~((1ULL << g) - 1);
		if (l == levels - 1 || !(d & 2)) { /* page, or block */
			uint64_t span = 1ULL << shift;
			return (oa & ~(span - 1)) | (va & (span - 1));
		}
		table = oa;
	}
	return 0;
}

static uint64_t xnu_rd64(uint64_t va)
{
	uint64_t pa = xnu_va_to_pa(va);
	return pa && !(pa & 7) ? *(volatile uint64_t *)pa : 0;
}

static char xnu_rd8(uint64_t va)
{
	uint64_t pa = xnu_va_to_pa(va);
	return pa ? *(volatile char *)pa : 0;
}

static void out_xnu_str(uint64_t va, int max)
{
	char c;
	for (int i = 0; i < max && (c = xnu_rd8(va + i)) != 0; i++) {
		out_putc(c);
	}
}

/* AAPCS64 va_list, as debugger_panic_args points at it */
struct xnu_va_list {
	uint64_t stack, gr_top, vr_top;
	int32_t gr_offs, vr_offs;
};

static uint64_t va_next(struct xnu_va_list *ap)
{
	uint64_t v;
	if (ap->gr_offs < 0) {
		v = xnu_rd64(ap->gr_top + (int64_t)ap->gr_offs);
		ap->gr_offs += 8;
	} else {
		v = xnu_rd64(ap->stack);
		ap->stack += 8;
	}
	return v;
}

/* The panic message: debugger_panic_str formatted with debugger_panic_args (integers in hex). */
static void show_panic_string(const struct xnu_syms *x)
{
	uint64_t fmt = x->panic_str ? xnu_rd64(x->panic_str) : 0;
	uint64_t argp = x->panic_args ? xnu_rd64(x->panic_args) : 0;
	struct xnu_va_list ap = { 0 };

	if (!fmt) {
		out("(no panic string)\n");
		return;
	}
	if (argp) {
		ap.stack = xnu_rd64(argp);
		ap.gr_top = xnu_rd64(argp + 8);
		ap.vr_top = xnu_rd64(argp + 16);
		uint64_t offs = xnu_rd64(argp + 24);
		ap.gr_offs = (int32_t)offs;
		ap.vr_offs = (int32_t)(offs >> 32);
	}
	out("panic: ");
	for (int i = 0; i < 1024; i++) {
		char c = xnu_rd8(fmt + i);
		if (!c) {
			break;
		}
		if (c != '%') {
			out_putc(c);
			continue;
		}
		/* flags, width, precision, length */
		do {
			c = xnu_rd8(fmt + ++i);
		} while (c && ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == ' ' || c == '#' || c == '.' ||
		    c == 'l' || c == 'h' || c == 'z' || c == 'j' || c == 't' || c == 'q' || c == '*'));
		if (!argp && c != '%') {
			out("<?>");
			continue;
		}
		switch (c) {
		case '%':
			out_putc('%');
			break;
		case 's':
			out_xnu_str(va_next(&ap), 200);
			break;
		case 'c':
			out_putc((char)va_next(&ap));
			break;
		case 'd':
		case 'i':
		case 'u': {
			uint64_t v = va_next(&ap);
			out_dec(v);
			out("(");
			out_hex(v);
			out(")");
			break;
		}
		case 0:
			i = 1024;
			break;
		default:
			out_hex(va_next(&ap));
			break;
		}
	}
	out("\n");
}

/* The symbol at or below a kernel address, from the Mach-O symbol table: "name+0xoff". */
static void out_sym(uint64_t addr)
{
	const struct mach_header_64 *mh = (const struct mach_header_64 *)xkernel;
	const struct load_command *lc;
	const struct symtab_command *st = NULL;
	uint64_t best = 0;
	const char *best_name = NULL;

	out_hex(addr);
	if (!xkernel) {
		return;
	}
	lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SYMTAB) {
			st = (const void *)lc;
		}
	}
	if (!st) {
		return;
	}
	const struct nlist_64 *sym = (const struct nlist_64 *)(xkernel + st->symoff);
	const char *strs = (const char *)(xkernel + st->stroff);
	for (uint32_t i = 0; i < st->nsyms; i++) {
		if ((sym[i].n_type & 0x0e) == 0x0e && sym[i].n_value <= addr && sym[i].n_value > best) { /* N_SECT */
			best = sym[i].n_value;
			best_name = strs + sym[i].n_strx;
		}
	}
	if (best_name && addr - best < 0x100000) {
		out(" ");
		out(best_name);
		out("+");
		out_hex(addr - best);
	}
}

static void show_backtrace(void)
{
	uint64_t fp = xnu_fp[0];

	out("TCR_EL1 ");
	out_hex(xnu_fp[2]);
	out(" TTBR1_EL1 ");
	out_hex(xnu_fp[3]);
	out(" fp ");
	out_hex(fp);
	out(" -> pa ");
	out_hex(xnu_va_to_pa(fp));
	out(" sym debugger_panic_str -> pa ");
	out_hex(xnu_va_to_pa(xsyms.panic_str));
	out(" (slide: ");
	out_hex(kva_to_pa(xsyms.panic_str));
	out(")\nbacktrace:\n  lr ");
	out_sym(xnu_fp[1]);
	out("\n");
	for (int i = 0; i < 24 && fp; i++) {
		uint64_t lr = xnu_rd64(fp + 8);
		if (!lr) {
			break;
		}
		out("  ");
		out_sym(lr);
		out("\n");
		fp = xnu_rd64(fp);
	}
}

/*
 * What XNU's text console shows, read back from the framebuffer: each 8x16 cell is looked up in
 * XNU's own font (iso_font, 16 bytes a character, bit 0 the leftmost pixel; video_console.c).
 * Proof that the text reached the screen, and a copy of it.
 */
static void read_screen(void)
{
	static uint32_t font_hash[256];
	uint64_t font = xsyms.iso_font ? kva_to_pa(xsyms.iso_font) : 0;
	const uint32_t cols = PANEL_W / 8, rows = PANEL_H / 16;
	uint32_t lit_cells = 0, known = 0, last_row = 0;
	static char line[PANEL_W / 8 + 1];

	if (!font || !fb_base) {
		return;
	}
	for (int ch = 0; ch < 256; ch++) {
		uint32_t h = 0;
		for (int r = 0; r < 16; r++) {
			h = h * 0x01000193u ^ *(volatile uint8_t *)(font + ch * 16 + r);
		}
		font_hash[ch] = h;
	}
	for (uint32_t row = 0; row < rows; row++) {
		for (uint32_t col = 0; col < cols; col++) {
			uint8_t bits[16];
			uint32_t h = 0, any = 0;
			for (uint32_t r = 0; r < 16; r++) {
				const volatile uint32_t *px = (const volatile uint32_t *)(fb_base + (uint64_t)(row * 16 + r) * fb_pitch) + col * 8;
				uint8_t b = 0;
				for (uint32_t x = 0; x < 8; x++) {
					uint32_t p = px[x];
					uint32_t lum = ((p >> 16) & 0xff) + ((p >> 8) & 0xff) + (p & 0xff);
					if (lum > 3 * 0x60) {
						b |= (uint8_t)(1u << x);
					}
				}
				bits[r] = b;
				any |= b;
			}
			char out_c = ' ';
			if (any) {
				lit_cells++;
				for (int inv = 0; inv < 2 && out_c == ' '; inv++) {
					h = 0;
					for (int r = 0; r < 16; r++) {
						h = h * 0x01000193u ^ (uint8_t)(inv ? ~bits[r] : bits[r]);
					}
					for (int ch = 0x21; ch < 0x7f; ch++) {
						if (font_hash[ch] == h) {
							out_c = (char)ch;
							known++;
							break;
						}
					}
				}
				if (out_c == ' ') {
					out_c = '#';
				}
			}
			line[col] = out_c;
		}
		line[cols] = 0;
		/* trailing spaces off; blank rows kept short */
		int n = (int)cols;
		while (n > 0 && line[n - 1] == ' ') {
			n--;
		}
		line[n] = 0;
		if (n) {
			last_row = row + 1;
		}
		dbg_puts(line);
		dbg_putc('\n');
	}
	dbg_puts("[screen: ");
	dbg_dec(lit_cells);
	dbg_puts(" cells lit, ");
	dbg_dec(known);
	dbg_puts(" read as characters, last text row ");
	dbg_dec(last_row);
	dbg_puts("]\n");
}

/*
 * XNU is back (start.S xnu_return_stub): MMU off, our vectors, our stack. Its log was
 * linearized and written back to RAM by XNU. Hand it to the watcher, or use the legacy path.
 */
void xnu_returned(uint64_t log_pa, uint64_t len, uint64_t reason, uint64_t code, uint64_t elr, uint64_t far)
{
	if (XNU_RETURN_VIA_WATCHER) {
		/* Publish data before the flag. Only the watcher may touch the log zones now. */
		return_log.pa = log_pa;
		return_log.len = len;
		return_log.reason = reason;
		return_log.code = code;
		return_log.elr = elr;
		return_log.far = far;
		dcache_clean_range((uint64_t)&return_log, sizeof(return_log));
		xnu_back = 1;
		dcache_clean_range((uint64_t)&xnu_back, sizeof(xnu_back));
		dbg_delay_ms(XNU_RETURN_WATCHER_GRACE_MS);
		/* No watcher (or it stalled): reset without racing it for pstore or chaining here. */
		wdt_reset();
	}
	struct span sp = { (const volatile char *)log_pa, len };

	wdt_disable();
#if TRACE_TAGS
	trace_tag("P4 xnu_returned");
#endif
	xnu_back = 1;
	marker_set(MARK_DONE);
	uint64_t screen = fbc.base;
	fbc.base = 0; /* nothing drawn over XNU's console before it has been read */
	dbg_puts("\n=== what the screen showed when XNU came back ===\n");
	read_screen();
	fbc.base = screen;
	fbc.fg = 0xffffff40u;
	out("\n=== XNU returned to mtkloader: reason ");
	out_dec(reason);
	out(reason == 0 ? " (end)" : reason == 1 ? " (early exception)" : reason == 2 ? " (checkpoint)" : "");
	out(" code ");
	out_hex(code);
	if (reason == 1) {
		out(" ELR ");
		out_hex(elr);
		out(" FAR ");
		out_hex(far);
	}
	out("\n");
	/* Did user space ever start? tasks_count is 1 while only the kernel's task exists. */
	if (xsyms.tasks_count) {
		out("tasks ");
		out_dec(rd32(kva_to_pa(xsyms.tasks_count)));
		if (xsyms.nprocs) {
			out(" processes ");
			out_dec(rd32(kva_to_pa(xsyms.nprocs)));
		}
		if (xsyms.initproc) {
			out(" initproc ");
			out_hex(*(volatile uint64_t *)kva_to_pa(xsyms.initproc));
		}
		out("\n");
	}
	if (reason != 1) {
		show_panic_string(&xsyms);
		show_backtrace();
	}
	out("=== XNU log (");
	out_dec(len);
	out(" bytes) ===\n");
	if (len > 4 * 1024 * 1024) {
		sp.n = 0;
	}
	plog_reset();          /* replace the watcher's last periodic snapshot, not append to it */
	save_log(&sp, 1);
	plog_flush();
	dbg_puts("=== end of XNU log ===\n");
	save_host_keep(&xsyms);
	show_log_tail(40);
#if XNU_RETURN_HOLD
	/*
	 * Keep the log on the screen and in ramoops. A reset would run the loader again, and its
	 * plog_reset() would drop the log just saved; the host reads it after a manual reset to
	 * fastboot (slot a). Test builds only: production returns to Android.
	 */
	out("=== holding: the log is in ramoops; reset to fastboot and boot slot a ===\n");
	plog_flush();
	for (;;) {
		__asm__ volatile("wfe");
	}
#else
	/*
	 * Android, not a reset: a reset boots this image again and a crash at the same place turns
	 * the phone into a loop through LK. The image carries the Android kernel, so chain it.
	 */
	dbg_delay_ms(2000);
	chain_android();
#endif
}

/*
 * After a watchdog reset: what XNU had printed (its message buffer, through its own page tables:
 * cpu_ttep, 4K granule, 39-bit kernel addresses as TCR_EL1 had them), whether its clock ticked
 * (loader_live.heartbeat), and any panic string.
 */
static void rescue_state(void)
{
	if (xsyms.cpu_ttep) {
		xnu_fp[3] = rd32(kva_to_pa(xsyms.cpu_ttep)) | (uint64_t)rd32(kva_to_pa(xsyms.cpu_ttep) + 4) << 32;
		xnu_fp[2] = 0x22a51a251aULL;
	}
	out("cpu_ttep ");
	out_hex(xnu_fp[3]);
	if (xsyms.live) {
		out(" heartbeat ");
		out_dec(*(volatile uint64_t *)kva_to_pa(xsyms.live + 8));
	}
	out("\n");
	show_panic_string(&xsyms);
	if (!xsyms.msgbufp || !xnu_fp[3]) {
		return;
	}
	uint64_t mb = xnu_rd64(xsyms.msgbufp);
	uint64_t w0 = xnu_rd64(mb), w1 = xnu_rd64(mb + 8), bufc = xnu_rd64(mb + 16);
	int32_t size = (int32_t)(w0 >> 32), bufx = (int32_t)w1;
	out("msgbuf ");
	out_hex(mb);
	out(" size ");
	out_dec((uint32_t)size);
	out(" bufx ");
	out_dec((uint32_t)bufx);
	out("\n--- kernel message buffer (from DRAM) ---\n");
	if (size <= 0 || size > 1024 * 1024 || bufx < 0 || bufx > size) {
		return;
	}
	uint64_t fbsave = fbc.base;
	fbc.base = 0;
	for (int pass = 0; pass < 2; pass++) {
		int from = pass == 0 ? bufx : 0, to = pass == 0 ? size : bufx;
		for (int i = from; i < to; i++) {
			char c = xnu_rd8(bufc + i);
			if (c) {
				dbg_putc(c);
			}
		}
	}
	fbc.base = fbsave;
	dbg_puts("\n--- end of message buffer ---\n");
}

/* The previous XNU never came back: its log is still in DRAM, at the addresses of its symbols. */
static void rescue_log(void)
{
	struct payload_info pi;
	struct xnu_syms s;

	out("\n=== mtkloader: rescuing the XNU log left in DRAM ===\n");
	if (!parse_payload(&pi)) {
		out("no XNU payload\n");
		return;
	}
	find_syms(pi.kernel, &s);
	if (!s.log || !s.log_len || !s.log_ring_at || !s.log_wrapped) {
		out("XNU log symbols not found\n");
		return;
	}
	/* osfmk/arm64/loader_return.c: a 256 KB head, then a 1 MB ring */
	const uint64_t head_sz = 256 * 1024, ring_sz = 1024 * 1024;
	const volatile char *log = (const volatile char *)kva_to_pa(s.log);
	uint32_t len = rd32(kva_to_pa(s.log_len));
	uint32_t ring_at = rd32(kva_to_pa(s.log_ring_at));
	uint8_t wrapped = *(const volatile uint8_t *)kva_to_pa(s.log_wrapped);
	struct span sp[3];
	int n = 0;

	out("loader_log_len ");
	out_dec(len);
	out(" ring_at ");
	out_dec(ring_at);
	out(" wrapped ");
	out_dec(wrapped);
	out("\n");
	if (ring_at > ring_sz) {
		ring_at = 0;
	}
	if (!wrapped) {
		if (len > head_sz + ring_sz) {
			len = head_sz + ring_sz;
		}
		sp[n++] = (struct span){ log, len };
	} else {
		sp[n++] = (struct span){ log, head_sz };
		sp[n++] = (struct span){ log + head_sz + ring_at, ring_sz - ring_at };
		sp[n++] = (struct span){ log + head_sz, ring_at };
	}
	xsyms = s;
	xkernel = pi.kernel;
	rescue_state();
	dbg_puts("=== XNU log (from DRAM; a few bits may have flipped in the reset) ===\n");
	save_log(sp, n);
	dbg_puts("=== end of XNU log ===\n");
	plog_flush();
	save_host_keep(&s);
	show_log_tail(40);
}

/*
 * Do the timers reach EL1 here? The virtual timer's PPI 27 is what XNU uses, and its interrupt
 * never arrives: the kernel idles for ever waiting for a root device that no timeout ever wakes.
 * Set up the GIC as XNU does, arm each timer in turn and see which one is taken.
 */
#define GICD_BASE   0x0c000000ULL
#define GICR_SGI    (0x0c040000ULL + 0x10000)

#if TIMER_PROBE
static void gic_cpu_prepare(void)
{
	uint64_t sre, ctlr;

	/*
	 * ICC_CTLR_EL1.EOImode: with it set, ICC_EOIR1_EL1 only drops the priority and the
	 * interrupt stays active until ICC_DIR_EL1 -- and XNU never writes that, so its first
	 * timer interrupt would also be its last. Clear it for whoever runs on this core next.
	 */
	__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
	out("  ICC_CTLR_EL1 ");
	out_hex(ctlr);
	out(ctlr & 2 ? " (EOImode=1: EOI does not deactivate)" : " (EOImode=0)");
	__asm__ volatile("msr ICC_CTLR_EL1, %0; isb" : : "r"(ctlr & ~2ULL));
	__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
	out(" -> ");
	out_hex(ctlr);
	out("\n");

	__asm__ volatile("mrs %0, ICC_SRE_EL1" : "=r"(sre));
	__asm__ volatile("msr ICC_SRE_EL1, %0; isb" : : "r"(sre | 1));
	__asm__ volatile("msr ICC_AP1R0_EL1, xzr");
	__asm__ volatile("msr ICC_PMR_EL1, %0" : : "r"(0xffUL));
	__asm__ volatile("msr ICC_BPR1_EL1, xzr");
	__asm__ volatile("msr ICC_IGRPEN1_EL1, %0; isb" : : "r"(1UL));
}
#endif

/*
 * EOImode (ICC_CTLR_EL1 bit 1) is what ATF/GenieZone leaves set on this board: ICC_EOIR1_EL1
 * then only drops the running priority, and the interrupt stays *active* until a write to
 * ICC_DIR_EL1. XNU writes only EOIR, so with EOImode set it takes one timer interrupt and never
 * sees another: it idles for ever, waiting for timeouts that do not come. Clear it here, on the
 * core the kernel is about to run on.
 */
static void gic_fix_eoimode(void)
{
	uint64_t ctlr;

	__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
	out("ICC_CTLR_EL1 ");
	out_hex(ctlr);
	out(ctlr & 2 ? " (EOImode set: clearing)" : " (EOImode clear)");
	if (ctlr & 2) {
		__asm__ volatile("msr ICC_CTLR_EL1, %0; isb" : : "r"(ctlr & ~2ULL));
		__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
		out(" -> ");
		out_hex(ctlr);
	}
	out("\n");
}

#if TIMER_PROBE
static int timer_try(int ppi, int virt)
{
	uint64_t f = dbg_freq(), now, grp;
	uint32_t before;

	/* Group 1 NS, default priority, enabled: the same as XNU's gic_v3_irq_cpu_init(). */
	wr32(GICR_SGI + 0x080, rd32(GICR_SGI + 0x080) | (1u << ppi));
	wr32(GICR_SGI + 0xd00, rd32(GICR_SGI + 0xd00) & ~(1u << ppi));
	*(volatile uint8_t *)(GICR_SGI + 0x400 + ppi) = 0xa0;
	wr32(GICR_SGI + 0x100, 1u << ppi);
	grp = rd32(GICR_SGI + 0x080);
	wr32(GICR_SGI + 0x380, 1u << ppi); /* nothing of an earlier try left active */
	irq_count = 0;
	irq_intid = 0;

  again:
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(now));
	if (virt) {
		__asm__ volatile("msr cntv_cval_el0, %0; msr cntv_ctl_el0, %1; isb" : : "r"(now + f / 10), "r"(1UL));
	} else {
		__asm__ volatile("msr cntp_cval_el0, %0; msr cntp_ctl_el0, %1; isb" : : "r"(now + f / 10), "r"(1UL));
	}
	before = rd32(GICR_SGI + 0x200);
	irq_wait(now + f / 2);

	out(virt ? "  virtual timer  PPI " : "  physical timer PPI ");
	out_dec((uint64_t)ppi);
	out(": IGROUPR0 ");
	out_hex(grp);
	out(grp & (1u << ppi) ? " (group 1)" : " (GROUP 0: not ours)");
	out(", ISPENDR0 ");
	out_hex(before);
	out("->");
	out_hex(rd32(GICR_SGI + 0x200));
	out(", ISACTIVER0 after EOI ");
	out_hex(rd32(GICR_SGI + 0x300));
	out(", irqs ");
	out_dec(irq_count);
	if (irq_count) {
		out(" intid ");
		out_dec(irq_intid);
	}
	out(", ISACTIVER0 ");
	out_hex(rd32(GICR_SGI + 0x300));
	out("\n");
	if (irq_count == 1) {
		goto again;     /* a second one proves the first was deactivated */
	}
	__asm__ volatile("msr cntv_ctl_el0, %0; msr cntp_ctl_el0, %0; isb" : : "r"(2UL));
	/* Leave this PPI as XNU must find it: disabled, not pending, not active. */
	wr32(GICR_SGI + 0x180, 1u << ppi); /* ICENABLER0 */
	wr32(GICR_SGI + 0x280, 1u << ppi); /* ICPENDR0   */
	wr32(GICR_SGI + 0x380, 1u << ppi); /* ICACTIVER0 */
	__asm__ volatile("dsb sy; isb");
	return irq_count != 0;
}

static void timer_probe(void)
{
	out("timer probe at EL1:\n");
	gic_cpu_prepare();
	timer_try(27, 1);
	timer_try(30, 0);
	/* and the CPU interface as it was, so nothing of ours is left in it */
	__asm__ volatile("msr ICC_IGRPEN1_EL1, xzr; msr ICC_AP1R0_EL1, xzr; isb");
	out("  GICR after cleanup: ISENABLER0 ");
	out_hex(rd32(GICR_SGI + 0x100));
	out(" ISPENDR0 ");
	out_hex(rd32(GICR_SGI + 0x200));
	out(" ISACTIVER0 ");
	out_hex(rd32(GICR_SGI + 0x300));
	out("\n");
}
#endif /* TIMER_PROBE */

/* ---- the watcher on the second core ---- */

static uint64_t watcher_l1[512] __attribute__((aligned(4096)));
static volatile uint64_t watcher_started __attribute__((aligned(64)));

static void marker_flush(void)
{
#if MARKER_PA && !NO_MARKER
	dcache_clean_range(MARKER_PA, 192);
#endif
}

static void plog_flush(void)
{
#if RAMOOPS_CONSOLE
	dcache_clean_range(RAMOOPS_CONSOLE, RAMOOPS_CONSOLE_SIZE);
#endif
	marker_flush();
}

#if TRACE_TAGS
static uint32_t entry_marker;

static void trace_prefix(void)
{
	dbg_puts("[TAG] ");
	if (XNU_IMAGE_EPOCH) {
		dbg_puts("image-epoch ");
		dbg_dec(XNU_IMAGE_EPOCH);
		dbg_putc(' ');
	}
}

static void trace_marker(void)
{
	uint64_t screen = fbc.base;
	enum loader_marker_action action = loader_marker_action(entry_marker, XNU_IMAGE_EPOCH, XNU_RETURN_VIA_WATCHER);

	fbc.base = 0;
	trace_prefix();
	dbg_puts("PM entry marker 0x");
	dbg_hex(entry_marker, 8);
	dbg_puts(action == LOADER_CHAIN ? " -> chain, preserve pstore\n" : action == LOADER_RESCUE ? " -> rescue_log\n" :
	    entry_marker ? " -> start, unowned marker ignored\n" : " -> start\n");
	fbc.base = screen;
}

/* A unique line (the system counter differs every boot) at each step of the normal path. */
static void trace_tag(const char *where)
{
	uint64_t screen = fbc.base, el, ticks = dbg_ticks();

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	/* Only touch the zone; neither UART nor framebuffer may be usable yet. */
	fbc.base = 0;
	trace_prefix();
	dbg_puts(where);
	dbg_puts(" ticks ");
	dbg_hex(ticks, 16);
	dbg_puts(" EL ");
	dbg_dec(el >> 2);
	dbg_puts("\n");
	plog_flush();
	fbc.base = screen;
}
#endif

/*
 * The log of the kernel that was started (xsyms, filled by run_xnu before the watcher starts), as
 * spans over its static loader_log: a 256 KB head, then a 1 MB ring (osfmk/arm64/loader_return.c).
 * 0 when the symbols are not there.
 */
static int kernel_log_spans(struct span *sp)
{
	const uint64_t head_sz = 256 * 1024, ring_sz = 1024 * 1024;

	if (!xsyms.log || !xsyms.log_len || !xsyms.log_ring_at || !xsyms.log_wrapped) {
		return 0;
	}
	const volatile char *log = (const volatile char *)kva_to_pa(xsyms.log);
	uint32_t len = rd32(kva_to_pa(xsyms.log_len));
	uint32_t ring_at = rd32(kva_to_pa(xsyms.log_ring_at));
	uint8_t wrapped = *(const volatile uint8_t *)kva_to_pa(xsyms.log_wrapped);
	int n = 0;

	if (!wrapped && !len) {
		return 0; /* keep the entry/jump tags until there is a kernel log to replace them */
	}
	if (len > head_sz + ring_sz) {
		len = head_sz + ring_sz;
	}
	if (ring_at > ring_sz) {
		ring_at = 0;
	}
	if (!wrapped) {
		sp[n++] = (struct span){ log, len };
	} else {
		sp[n++] = (struct span){ log, head_sz };
		sp[n++] = (struct span){ log + head_sz + ring_at, ring_sz - ring_at };
		sp[n++] = (struct span){ log + head_sz, ring_at };
	}
	return n;
}

/*
 * A fresh snapshot into ramoops: the zone holds this run's log and nothing older, so every
 * snapshot replaces the one before. The watcher runs with its caches on; clean before a reset.
 */
static void snapshot_spans(const struct span *sp, int n)
{
	struct span all[4];
	int m = 0;

	/* the loader's own report lines, ahead of the kernel's log */
	if (keep_len) {
		all[m++] = (struct span){ keep_buf, keep_len };
	}
	for (int i = 0; i < n && m < (int)(sizeof all / sizeof all[0]); i++) {
		all[m++] = sp[i];
	}
	if (!m) {
		return;
	}
	plog_reset();
#if TRACE_TAGS
	trace_marker();       /* keep the pre-XNU marker decision in later snapshots */
#endif
	save_log(all, m);
	plog_flush();
}

static void snapshot_log(void)
{
	struct span sp[3];
	int n = kernel_log_spans(sp);

	snapshot_spans(sp, n);
}

static void __attribute__((noreturn)) watcher_finish(const char *message)
{
	save_host_keep(&xsyms);
	dbg_puts(message);
	marker_set(MARK_DONE);
	plog_flush();
	reset_board();
}

static void __attribute__((noreturn)) watcher_finish_return(void)
{
	dcache_clean_range((uint64_t)&return_log, sizeof(return_log));
	fbc.base = 0;
	if (loader_return_log_valid(XNU_PHYS_BASE, XNU_MEM_SIZE, return_log.pa, return_log.len)) {
		struct span sp = { (const volatile char *)return_log.pa, return_log.len };

		snapshot_spans(&sp, 1);
	} else {
		snapshot_log();
		dbg_puts("watcher: no valid returned log buffer\n");
	}
	dbg_puts("watcher: return reason ");
	dbg_dec(return_log.reason);
	dbg_puts(" code 0x");
	dbg_hex(return_log.code, 16);
	if (return_log.reason == 1) {
		dbg_puts(" ELR 0x");
		dbg_hex(return_log.elr, 16);
		dbg_puts(" FAR 0x");
		dbg_hex(return_log.far, 16);
	}
	dbg_putc('\n');
	watcher_finish("=== watcher: XNU returned; resetting through LK ===\n");
}

/*
 * XNU never came back (no timer, a hang): with its caches visible through our own cacheable
 * mapping, take what it shows and has written, put it into ramoops and reset the board.
 */
void watcher_main(void)
{
	for (int i = 0; i < 512; i++) {
		uint64_t pa = (uint64_t)i << 30;
		if (i == 0) {
			watcher_l1[i] = pa | (1u << 10) | (0u << 2) | 1;            /* MMIO: device */
		} else if (i < 8) {
			watcher_l1[i] = pa | (1u << 10) | (3u << 8) | (1u << 2) | 1; /* DRAM: normal WB, inner shareable */
		} else {
			watcher_l1[i] = 0;
		}
	}
	mmu_on((uint64_t)watcher_l1);
	watcher_started = 1;
	dcache_clean_range((uint64_t)&watcher_started, 8);

	/* With no timeout the watcher lives as long as XNU does: only the periodic snapshots run. */
	uint64_t end = XNU_WATCH_SECONDS ? dbg_ticks() + dbg_freq() * XNU_WATCH_SECONDS : 0;
	uint64_t next_save = dbg_ticks() + dbg_freq() * XNU_LOG_SAVE_SECONDS;
	for (;;) {
		dcache_clean_range((uint64_t)&xnu_back, 8);
		enum loader_watch_action action = loader_watch_action(xnu_back, XNU_WATCH_SECONDS && dbg_ticks() >= end,
		    XNU_RETURN_VIA_WATCHER);

		if (action == WATCH_RETURN) {
			watcher_finish_return();
		}
		if (action == WATCH_PARK) {
			for (;;) {
				__asm__ volatile("wfe");
			}
		}
		if (action == WATCH_TIMEOUT) {
			break;
		}
		if (XNU_LOG_SAVE_SECONDS && dbg_ticks() >= next_save) {
			snapshot_log();
			next_save = dbg_ticks() + dbg_freq() * XNU_LOG_SAVE_SECONDS;
		}
		dbg_delay_ms(100);
	}
	fbc.base = 0; /* the screen is XNU's: read it, do not draw on it */
	if (XNU_RETURN_VIA_WATCHER) {
		/* The return may race the deadline. Either way, avoid MMIO probes and page walks. */
		snapshot_log();
		watcher_finish("=== watcher: deadline expired; resetting through LK ===\n");
	}
	marker_set(MARK_DONE);
	dbg_puts("\n=== watcher: XNU still running after " );
	dbg_dec(XNU_WATCH_SECONDS);
	dbg_puts(" s, snapshot ===\n");
	if (xsyms.cpu_ttep) {
		xnu_fp[3] = *(volatile uint64_t *)kva_to_pa(xsyms.cpu_ttep);
		xnu_fp[2] = 0x22a51a251aULL;
	}
	dbg_puts("cpu_ttep ");
	dbg_hex(xnu_fp[3], 10);
	if (xsyms.live) {
		dbg_puts(" heartbeat ");
		dbg_dec(*(volatile uint64_t *)kva_to_pa(xsyms.live + 8));
	}
	if (xsyms.log_len) {
		dbg_puts(" loader_log_len ");
		dbg_dec(rd32(kva_to_pa(xsyms.log_len)));
	}
	/* Where the first core is: find its PMU in the cpu_dbgapb window, sample PMPCSR. */
	{
		const uint64_t win = 0x0e010000ULL; /* cpu_dbgapb, core 0 */
		uint64_t fb_saved = fbc.base, pmu = 0;
		out("\ncpu_dbgapb components:");
		for (uint64_t off = 0; off < 0x100000; off += 0x10000) {
			uint64_t b = win + off;
			uint32_t cidr1 = rd32(b + 0xff4), devarch = rd32(b + 0xfbc), devtype = rd32(b + 0xfcc);
			out("\n  +");
			out_hex(off);
			out(" CIDR1 ");
			out_hex(cidr1);
			out(" DEVARCH ");
			out_hex(devarch);
			out(" DEVTYPE ");
			out_hex(devtype);
			if ((devarch & 0xffff) == 0x2a16) { /* ARM PMU v3 */
				pmu = b;
			}
		}
		out("\n");
		if (pmu) {
			wr32(pmu + 0xfb0, 0xc5acce55u);
			out("cpu0 PC samples (PMPCSR):\n");
			for (int i = 0; i < 24; i++) {
				uint32_t lo = rd32(pmu + 0x200);
				uint32_t hi = rd32(pmu + 0x204);
				uint64_t pc = ((uint64_t)hi << 32 | lo) & 0x00ffffffffffffffULL;
				if (pc >> 47) {
					pc |= 0xff00000000000000ULL;
				}
				out("  ");
				out_sym(pc);
				out("\n");
				dbg_delay_ms(15);
			}
		}
		fbc.base = fb_saved;
	}
	/*
	 * Is the virtual timer's PPI 27 even reaching the first core? GICR frame 0 is its
	 * redistributor (SGI/PPI page at +0x10000); pending but not active means the GIC latched
	 * the timer and the CPU interface refused it, nothing pending means no timer at all.
	 */
	{
		const uint64_t gicd = 0x0c000000ULL, gicr = 0x0c040000ULL, sgi = gicr + 0x10000;
		dbg_puts("GICD_CTLR ");
		dbg_hex(rd32(gicd + 0x000), 8);
		dbg_puts(" TYPER ");
		dbg_hex(rd32(gicd + 0x004), 8);
		dbg_puts("\nGICR_CTLR ");
		dbg_hex(rd32(gicr + 0x000), 8);
		dbg_puts(" WAKER ");
		dbg_hex(rd32(gicr + 0x014), 8);
		dbg_puts(" TYPER ");
		dbg_hex(rd32(gicr + 0x008), 8);
		dbg_putc(' ');
		dbg_hex(rd32(gicr + 0x00c), 8);
		dbg_puts("\nGICR_SGI: IGROUPR0 ");
		dbg_hex(rd32(sgi + 0x080), 8);
		dbg_puts(" IGRPMODR0 ");
		dbg_hex(rd32(sgi + 0xd00), 8);
		dbg_puts(" ISENABLER0 ");
		dbg_hex(rd32(sgi + 0x100), 8);
		dbg_puts("\n          ISPENDR0 ");
		dbg_hex(rd32(sgi + 0x200), 8);
		dbg_puts(" ISACTIVER0 ");
		dbg_hex(rd32(sgi + 0x300), 8);
		dbg_puts(" IPRIORITY27 ");
		dbg_hex(*(volatile uint8_t *)(sgi + 0x400 + 27), 2);
		dbg_puts(" ICFGR1 ");
		dbg_hex(rd32(sgi + 0xc04), 8);
		dbg_puts("\n");
	}
	if (xsyms.gic_unhandled_count) {
		dbg_puts("kernel: gic_unhandled_count ");
		dbg_dec(*(volatile uint64_t *)kva_to_pa(xsyms.gic_unhandled_count));
		dbg_puts(" last_unhandled ");
		dbg_dec(rd32(kva_to_pa(xsyms.gic_last_unhandled)));
		dbg_puts(" active_iar[0] ");
		dbg_hex(*(volatile uint64_t *)kva_to_pa(xsyms.gic_active_iar), 16);
		dbg_puts("\n");
	}

	dbg_puts("\n=== what the screen shows ===\n");
	read_screen();
	show_panic_string(&xsyms);
	if (xsyms.msgbufp && xnu_fp[3]) {
		uint64_t mb = xnu_rd64(xsyms.msgbufp);
		uint64_t w0 = xnu_rd64(mb), w1 = xnu_rd64(mb + 8), bufc = xnu_rd64(mb + 16);
		int32_t size = (int32_t)(w0 >> 32), bufx = (int32_t)w1;
		dbg_puts("--- kernel message buffer ---\n");
		if (size > 0 && size <= 1024 * 1024 && bufx >= 0 && bufx <= size) {
			for (int pass = 0; pass < 2; pass++) {
				int from = pass == 0 ? bufx : 0, to = pass == 0 ? size : bufx;
				for (int i = from; i < to; i++) {
					char c = xnu_rd8(bufc + i);
					if (c) {
						dbg_putc(c);
					}
				}
			}
		}
		dbg_puts("\n--- end of message buffer ---\n");
	}
	dbg_puts("--- loader_log snapshot ---\n");
	snapshot_log();
	watcher_finish("=== end of watcher snapshot ===\n");
}

static void watcher_start(void)
{
	if (!XNU_WATCH_SECONDS && !XNU_LOG_SAVE_SECONDS && !XNU_RETURN_VIA_WATCHER) {
		return;
	}
	watcher_started = 0;
	int64_t r = psci_cpu_on((uint64_t)WATCH_CORE << 8, (uint64_t)watcher_entry, 0);
	out("watcher on cpu");
	out_dec(WATCH_CORE);
	out(": PSCI CPU_ON ");
	out_dec((uint64_t)r);
	for (int i = 0; i < 100 && !watcher_started; i++) {
		dbg_delay_ms(10);
	}
	out(watcher_started ? ", running\n" : ", not seen\n");
	plog_flush();   /* keep the answer in DRAM even if XNU hangs before it can hand its log back */
}

/* ---- starting XNU ---- */

/* ---- how fast the cores are running ---- */

/*
 * What the boot loader left the cores at, in megahertz. The system counter runs at a fixed rate
 * whatever the cores do, so counting core cycles between two of its ticks gives the core's clock
 * directly. Nothing here changes a frequency -- it only asks, because a kernel that finds itself
 * on a core the boot loader parked at a third of its speed is worth knowing about before anyone
 * sets about raising it.
 */
static uint32_t cpu_mhz(void)
{
	uint64_t pmcr, cycles_before, cycles_after, ticks_before, ticks_after, hz = dbg_freq();

	__asm__ volatile("mrs %0, pmcr_el0" : "=r"(pmcr));
	__asm__ volatile("msr pmcr_el0, %0" : : "r"((pmcr | 5u) & ~2u));   /* enable, reset the count */
	__asm__ volatile("msr pmcntenset_el0, %0" : : "r"(1ull << 31));
	__asm__ volatile("isb");

	ticks_before = dbg_ticks();
	__asm__ volatile("mrs %0, pmccntr_el0" : "=r"(cycles_before));
	dbg_delay_ms(20);
	__asm__ volatile("mrs %0, pmccntr_el0" : "=r"(cycles_after));
	ticks_after = dbg_ticks();

	if (cycles_after <= cycles_before || ticks_after <= ticks_before) {
		return 0;                       /* the counter is not ours to read */
	}
	return (uint32_t)(((cycles_after - cycles_before) * hz) /
	    ((ticks_after - ticks_before) * 1000000ull));
}

/* ---- the touch screen, before the kernel wants it ---- */

#if BOARD_TOUCH_TCM
/*
 * Room for the firmware and the fourteen header bytes in front of it: plain DRAM that nothing
 * else wants. The loader's image ends before 0x400c0000, XNU's log ring sits at 0x47b1c9c0 and
 * ramoops at 0x4d0e0000, XNU's own memory starts at 0xc0000000, and DRAM covers all of it.
 */
#define TOUCH_STAGE         0x50000000ULL

/* The SPI clock mux as we found it, so that Android can be given it back that way. */
static uint32_t touch_clk_cfg2;
static int touch_clk_cfg2_seen;

/*
 * The controller keeps its firmware in RAM and loses it at every reset, so whoever boots the
 * phone has to send it afresh -- Android does this at every start, and so must we before a
 * kernel of ours can expect to read a finger. This is that sequence: open the bus, reset the
 * chip into its ROM bootloader, send the image as one message, pause, and give the go command,
 * after which the chip introduces itself unasked saying what it now runs.
 *
 * Returns the mode it reached: 1 or 2 mean the firmware is up. Nothing here is fatal -- a phone
 * whose screen cannot be touched still boots.
 */
static uint8_t touch_bring_up_once(void)
{
	static const uint32_t gate_clr[4] = { 0x8c, 0xa8, 0xc4, 0x84 };
	uint8_t buf[64], code = 0;
	uint32_t got = 0;
	uint8_t *stage = (uint8_t *)TOUCH_STAGE;

	for (int i = 0; i < 4; i++) {
		wr32(INFRACFG_BASE + gate_clr[i], 0xffffffffu);
	}
	__asm__ volatile("dsb sy");
	touch_clk_cfg2 = rd32(TOPCKGEN_BASE + CLK_CFG_2);
	touch_clk_cfg2_seen = 1;
	spi_pins_to_spi2();
	spi_setup();

	tcm_reset();
	if (tcm_read_patiently(&code, buf, sizeof(buf), &got) != 1 || got < 2) {
		out("touch: the controller said nothing after a reset (code ");
		out_hex(code);
		out(")\n");
		return 0;
	}
	out("touch: after a reset, code ");
	out_hex(code);
	out(", mode ");
	out_hex(buf[1]);
	out("\n");
	if (buf[1] != TCM_MODE_ROMBOOT) {
		out("touch: not in its ROM bootloader (mode ");
		out_hex(buf[1]);
		out("), leaving it alone\n");
		return buf[1];
	}

	/* The message whole in DRAM -- command, length, header, image -- to go out in one breath. */
	memcpy(stage + TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER, touch_fw, TOUCH_FW_SIZE);
	tcm_load_firmware(stage);
	if (tcm_read_patiently(&code, buf, sizeof(buf), &got) != 1 || code != TCM_STATUS_OK) {
		out("touch: the image was not taken (");
		out_hex(code);
		out(")\n");
		return 0;
	}
	out("touch: the image was taken\n");
	tcm_run_firmware();
	for (uint32_t waited = 0; waited < 4000; waited += 10) {
		if (!tcm_irq()) {
			dbg_delay_ms(10);
			continue;
		}
		if (tcm_read(&code, buf, sizeof(buf), &got) != 1) {
			dbg_delay_ms(10);
			waited += 10;
			continue;
		}
		out("touch: it said code ");
		out_hex(code);
		out(" after ");
		out_hex(waited);
		out(" ms\n");
		if (code == TCM_REPORT_IDENTIFY && got >= 2) {
			out("touch: ");
			for (uint32_t i = 2; i < got && i < 18; i++) {
				out_putc(buf[i] >= 0x20 && buf[i] < 0x7f ? (char)buf[i] : ' ');
			}
			out(" is up, mode ");
			out_hex(buf[1]);
			out("\n");
			return buf[1];
		}
	}
	out("touch: it never said it was up\n");
	return 0;
}

/*
 * The whole sequence, up to six times, waiting a little longer between tries each time. Now and then the chip takes the image and then says
 * nothing after the go command -- two runs in four did -- and a fresh start from a reset brings
 * it up; this was what left iOS without a touch screen.
 */
static uint8_t touch_bring_up(void)
{
	for (int attempt = 1; attempt <= 6; attempt++) {
		uint8_t mode = touch_bring_up_once();

		if (mode == TCM_MODE_APPLICATION || mode == TCM_MODE_HOSTDOWNLOAD) {
			return mode;
		}
		out("touch: attempt ");
		out_dec((uint32_t)attempt);
		out(" failed, starting over\n");
		dbg_delay_ms(100 * (uint32_t)attempt);  /* a little longer each time for the chip to settle */
	}
	return 0;
}

#else
/* No TCM touch controller on this board: the probe and its firmware are not part of it. */
static void touch_bring_up(void) {}
#endif /* BOARD_TOUCH_TCM */

/* ---- the big cores' clock ---- */

/*
 * ARMPLL_CON1 (apmixedsys + 0x20c/0x21c): bit 31 asks for a new value, bits 24..26 the post
 * divider, bits 0..21 the multiplier of 26 MHz / 2^14. Reading them says what LK left the big and
 * little clusters at, without writing anything; that is the first question when user space is
 * slow, because this kernel has no CPU DVFS of its own.
 */
#define APMIXED_BASE        0x1000c000ULL
#define ARMPLL_CON1         0x20c       /* MT6768's big cluster */
#define ARMPLL_LITTLE_CON1  0x21c       /* MT6768's little cluster */
#define ARMPLL_6785_BIG_CON1    0x214   /* MT6785: cpu6/7 (cpufreq_v1, ARMPLL_L) */
#define ARMPLL_6785_LITTLE_CON1 0x204   /* MT6785: cpu0-5 (ARMPLL_LL) */
#if BOARD_MT6785
#define ARMPLL_REPORT_BIG     ARMPLL_6785_BIG_CON1
#define ARMPLL_REPORT_LITTLE  ARMPLL_6785_LITTLE_CON1
#else
#define ARMPLL_REPORT_BIG     ARMPLL_CON1
#define ARMPLL_REPORT_LITTLE  ARMPLL_LITTLE_CON1
#endif

static uint32_t
armpll_mhz(uint32_t con1)
{
	uint32_t post = 1u << ((con1 >> 24) & 7u);

	return (uint32_t)((uint64_t)(con1 & 0x3fffffu) * 26u / (1u << 14) / post);
}

/*
 * MT6785's big cluster (Linux cpufreq_v1/src/mach/mt6785): cpu6/7 use VPROC1 and ARMPLL_L_CON1
 * 0x214. The vendor table runs 2002 MHz at 1.100 V; the cluster is still off while the loader
 * runs, so the PLL and its rail can be changed without anything executing on them.
 */
#define MT6359_VPROC1_DBG0  0x1726
#define MT6359_VPROC1_ELR0  0x172e
#define ARMPLL_L_CON1       0x214
#define MCUCFG_CKDIV1_L     0x0c53a2a4u

static uint32_t
vproc_uv(uint16_t selector)
{
	return 400000u + (selector & 0x7fu) * 6250u;
}

#if BOARD_BIG_CPU_MHZ
static void
big_cpu_clock(void)
{
	const uint32_t target_uv = BOARD_BIG_CPU_UV;
	uint16_t dbg = 0, elr = 0, target_sel;
	uint32_t con1, dds, back, ckdiv;
	bool raised = false;

	if (target_uv < 400000u || target_uv > 1193750u || (target_uv - 400000u) % 6250u) {
		out("cpu: bad BOARD_BIG_CPU_UV\n");
		return;
	}
	target_sel = (uint16_t)((target_uv - 400000u) / 6250u);
	if (!pwrap_read(MT6359_VPROC1_DBG0, &dbg) || !pwrap_read(MT6359_VPROC1_ELR0, &elr)) {
		out("cpu: the PMIC does not answer; big cluster left as LK set it\n");
		return;
	}
	con1 = rd32(APMIXED_BASE + ARMPLL_L_CON1);
	out("cpu: big ");
	out_dec(armpll_mhz(con1));
	out(" MHz at ");
	out_dec(vproc_uv(dbg) / 1000);
	out(" mV -> ");
	out_dec(BOARD_BIG_CPU_MHZ);
	out(" MHz at ");
	out_dec(target_uv / 1000);
	out(" mV\n");
	if ((dbg & 0x7fu) < target_sel) {
		uint16_t new_elr = (elr & ~0x7fu) | target_sel;

		if (!pwrap_write(MT6359_VPROC1_ELR0, new_elr)) {
			out("cpu: VPROC1 write failed; big cluster left as LK set it\n");
			return;
		}
		for (int i = 0; i < 20; i++) {
			dbg_delay_ms(1);
			if (pwrap_read(MT6359_VPROC1_DBG0, &dbg) && (dbg & 0x7fu) >= target_sel) {
				raised = true;
				break;
			}
		}
		if (!raised) {
			(void)pwrap_write(MT6359_VPROC1_ELR0, elr);
			out("cpu: VPROC1 did not reach the target; restored\n");
			return;
		}
	}
	dds = ((uint32_t)BOARD_BIG_CPU_MHZ << 14) / 26u;
	back = (con1 & ~0x3fffffu & ~(7u << 24)) | (dds & 0x3fffffu) | (1u << 31);
	wr32(APMIXED_BASE + ARMPLL_L_CON1, back);
	__asm__ volatile("dsb sy");
	dbg_delay_us(20);
	back = rd32(APMIXED_BASE + ARMPLL_L_CON1);
	if ((back & 0x3fffffu) != (dds & 0x3fffffu) || ((back >> 24) & 7u) != 0) {
		wr32(APMIXED_BASE + ARMPLL_L_CON1, con1);
		if (raised) {
			(void)pwrap_write(MT6359_VPROC1_ELR0, elr);
		}
		out("cpu: ARMPLL_L readback mismatch; restored\n");
		return;
	}
	/* The cluster's own divider; 8 is /1 (Linux pll_to_clk()). */
	ckdiv = rd32(MCUCFG_CKDIV1_L);
	wr32(MCUCFG_CKDIV1_L, (ckdiv & ~(0x1fu << 17)) | (8u << 17));
	__asm__ volatile("dsb sy");
	back = rd32(APMIXED_BASE + ARMPLL_L_CON1);
	out("cpu: big now ");
	out_dec(armpll_mhz(back));
	out(" MHz, CKDIV1_L ");
	out_hex((rd32(MCUCFG_CKDIV1_L) >> 17) & 0x1fu);
	out("\n");
}
#else
static void big_cpu_clock(void) {}
#endif

static void
big_cores_clock(void)
{
	out("cpu clocks: big ");
	out_dec(armpll_mhz(rd32(APMIXED_BASE + ARMPLL_REPORT_BIG)));
	out(" MHz, little ");
	out_dec(armpll_mhz(rd32(APMIXED_BASE + ARMPLL_REPORT_LITTLE)));
	out(" MHz (read-only)\n");
	big_cpu_clock();
#if BOARD_BIG_CORES_CLOCK
#define BIG_MHZ             1176u
	/*
	 * LK leaves the big cluster (Cortex-A75) at 1087 MHz with its rail at 800 mV. MediaTek's own
	 * table for this chip (cpufreq_v1, mach/mt6768, "OPP table B") runs it at 1176 MHz at that
	 * very voltage, so it goes there: no rail is touched. The cluster is still off while the
	 * loader runs -- XNU wakes those cores later -- so nothing executes on the PLL meanwhile.
	 */
	uint32_t before = rd32(APMIXED_BASE + ARMPLL_CON1), post = (before >> 24) & 7u;
	uint32_t pcw = (uint32_t)(((uint64_t)BIG_MHZ << post) * 16384u / 26u);

	if (post != 1 || (before & 0x3fffffu) >= pcw) {
		return;                         /* not what LK is known to leave: leave it alone */
	}
	wr32(APMIXED_BASE + ARMPLL_CON1, (1u << 31) | (post << 24) | pcw);
	__asm__ volatile("dsb sy");
	dbg_delay_us(20);
	out("big cores: ");
	out_dec(armpll_mhz(before));
	out(" -> ");
	out_dec(armpll_mhz(rd32(APMIXED_BASE + ARMPLL_CON1)));
	out(" MHz at the same 800 mV\n");
#endif
}

static void __attribute__((noreturn)) run_xnu(void)
{
	struct payload_info pi;
	struct xnu_syms s;

#if BISECT_AT == 6
	trace_tag("R0 run_xnu entered");
	bisect_park();
#endif

	/*
	 * A board that has not chosen XNU's physical window (BOARD_XNU_MEM_SIZE 0) gets a refusal,
	 * not memory that may belong to the modem, the TEE or nobody. devices/rosemary/loader.h
	 * says what is missing.
	 */
	if (XNU_MEM_SIZE == 0) {
		out("ERROR: XNU's memory window is not set for " BOARD_NAME ".\n");
		out("       BOARD_XNU_MEM_SIZE is 0; take the memory node and the reserved-memory\n");
		out("       regions from the stock DTB, then set it in the device's loader.h.\n");
		dbg_delay_ms(5000);
		chain_android();
	}

	out("run_xnu: parsing the payload\n");
	if (!parse_payload(&pi)) {
		out("ERROR: no XNU payload in this image\n");
		dbg_delay_ms(5000);
		chain_android();
	}
	firmware_from_bootimg(&pi);
	out("XNU kernel ");
	out_dec(pi.kernel_size);
	out(" bytes, ramdisk ");
	out_dec(pi.ramdisk_size);
	out(" bytes\n");
	out("payload: firmware mcu ");
	out_dec(pi.firmware_size[0]);
	out(", bt ");
	out_dec(pi.firmware_size[1]);
	out(", wifi ");
	out_dec(pi.firmware_size[2]);
	out(", mcupatch ");
	out_dec(pi.firmware_size[3]);
	out("\n");
	out("kernel: loading segments\n");
#if BISECT_AT == 7
	trace_tag("R1 payload parsed");
	bisect_park();
#endif

	const struct mach_header_64 *mh = (const struct mach_header_64 *)pi.kernel;
	uint64_t vm_hi = 0, entry_va = 0;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *sg = (const void *)lc;
			if (sg->vmsize == 0) {
				continue;
			}
			if (sg->vmaddr + sg->vmsize > vm_hi) {
				vm_hi = sg->vmaddr + sg->vmsize;
			}
			uint64_t dst_pa = kva_to_pa(sg->vmaddr);
			memset((void *)dst_pa, 0, sg->vmsize);
			memcpy((void *)dst_pa, pi.kernel + sg->fileoff, sg->filesize);
		} else if (lc->cmd == LC_UNIXTHREAD) {
			entry_va = ((const uint64_t *)((const uint8_t *)lc + 16))[32];
		}
	}
	out("kernel at ");
	out_hex(kva_to_pa(0xfffffff007004000ULL));
	out(", entry ");
	out_hex(kva_to_pa(entry_va));
	out("\n");
#if BISECT_AT == 8
	trace_tag("R2 segments loaded");
	bisect_park();
#endif

	find_syms(pi.kernel, &s);
	xsyms = s;
	xkernel = pi.kernel;

	/* XNU's console colors (32 bpp column) opaque. */
	if (s.vc_colors) {
		volatile uint32_t *c = (volatile uint32_t *)kva_to_pa(s.vc_colors);
		for (int i = 0; i < 8; i++) {
			c[i * 4 + 2] |= 0xff000000u;
		}
		out("vc_colors: alpha set\n");
	}

	/*
	 * This kernel's serial console is a PL011 driver (vmapple_uart): its transmit_ready waits
	 * for a flag the MediaTek UART does not have, so "serial=3" hangs there forever. Make
	 * transmit_ready return 1 and transmit_data do nothing; kprintf then reaches loader_log
	 * (and mt6577_uart_putc, which the kernel calls as well and which drives this UART right).
	 */
	if (s.uart_tx_ready && s.uart_tx_data) {
		volatile uint32_t *r = (volatile uint32_t *)kva_to_pa(s.uart_tx_ready);
		volatile uint32_t *d = (volatile uint32_t *)kva_to_pa(s.uart_tx_data);
		r[0] = 0x52800020u; /* mov w0, #1 */
		r[1] = 0xd65f03c0u; /* ret        */
		d[0] = 0xd65f03c0u; /* ret        */
		/*
		 * ... and the byte itself goes to loader_log_putc, which keeps it in the kernel's log
		 * buffer: that is how anything the first programs print reaches us at all. (This
		 * build of loader_log_putc calls nothing, so there is no way back round.)
		 */
		if (s.log_putc) {
			int64_t rel = (int64_t)(s.log_putc - s.uart_tx_data) >> 2;

			if (rel >= -(1 << 25) && rel < (1 << 25)) {
				d[0] = 0x14000000u | ((uint32_t)rel & 0x03ffffffu);
			}
		}
		/* and no input: the kernel's serial keyboard would otherwise read this UART's
		 * receive register, which here is another register entirely, for ever. */
		if (s.uart_rx_ready) {
			volatile uint32_t *rx = (volatile uint32_t *)kva_to_pa(s.uart_rx_ready);
			rx[0] = 0x52800000u; /* mov w0, #0 */
			rx[1] = 0xd65f03c0u; /* ret        */
		}
		out("vmapple_uart: transmit_ready patched, transmit_data -> loader_log_putc, receive off\n");
	}

	/*
	 * Everything written to /dev/console -- the kernel's own text and whatever the first
	 * programs print -- goes through uart_putc, and on this phone that is a PL011 driver
	 * writing into nothing. Send it to loader_log_putc instead (same argument, a character in
	 * w0), which keeps it in the kernel's log buffer and puts it out of the MediaTek UART as
	 * well. Without this the only voice userland has is lost.
	 */
	if (s.log_putc) {
		/* uart_putc is kprintf's way out, uart_putc_options the console's (and so userland's) */
		const uint64_t from[2] = { 0, 0 };

		for (int i = 0; i < 2; i++) {
			if (!from[i]) {
				continue;
			}
			volatile uint32_t *at = (volatile uint32_t *)kva_to_pa(from[i]);
			int64_t rel = (int64_t)(s.log_putc - from[i]) >> 2;

			if (rel >= -(1 << 25) && rel < (1 << 25)) {
				at[0] = 0x14000000u | ((uint32_t)rel & 0x03ffffffu); /* b loader_log_putc */
			}
		}
		out("uart_putc and uart_putc_options -> loader_log_putc\n");
	}

	/*
	 * EOImode is per processor, and gic_fix_eoimode() below only reaches the one this code runs
	 * on. Every other core comes out of PSCI CPU_ON with the bit set again, takes one timer
	 * interrupt and goes deaf: with four cores iOS crawled on the one that worked, and the
	 * kernel's own heartbeat beat 3 times in 840 seconds.
	 *
	 * Each core calls gic_v3_irq_cpu_init() for itself, and in it writes zero to ICC_BPR1_EL1.
	 * That instruction becomes a write of zero to ICC_CTLR_EL1, which clears EOImode (and CBPR,
	 * which wants to be zero anyway). What is given up is BPR1 = 0, the preemption grouping,
	 * which keeps its reset value -- a small thing beside a core whose timer never fires again.
	 */
	if (s.gic_cpu_init) {
		volatile uint32_t *at = (volatile uint32_t *)kva_to_pa(s.gic_cpu_init);
		int done = 0;

		for (int i = 0; i < 256 && !done; i++) {
			if (at[i] == 0xd518cc7fu) {          /* msr ICC_BPR1_EL1, xzr */
				at[i] = 0xd518cc9fu;         /* msr ICC_CTLR_EL1, xzr */
				done = 1;
			}
		}
		out(done ? "gic_v3_irq_cpu_init: every core clears EOImode\n" :
		    "gic_v3_irq_cpu_init: the BPR1 write is not where it was -- EOImode stays set\n");
	}

	/* Have XNU come back here on a panic or an early exception. */
	if (s.stub_slot) {
		volatile uint64_t *slot = (volatile uint64_t *)kva_to_pa(s.stub_slot);
		if (slot[0] == 0x545352444c554e58ULL) { /* "XNULDRST" */
			slot[1] = (uint64_t)xnu_return_stub;
			slot[2] = XNU_CHECKPOINT;
			slot[3] = XNU_SLIDE;
			out("return stub at ");
			out_hex(slot[1]);
			out("\n");
		}
	}

	uint64_t kern_hi = (kva_to_pa(vm_hi) + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t rd_pa = kern_hi;
	uint64_t rd_size = (pi.ramdisk_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	if (rd_size) {
		memset((void *)rd_pa, 0, rd_size);
		memcpy((void *)rd_pa, pi.ramdisk, pi.ramdisk_size);
	}
	/* and the big one off the flash, if it is there (with XNU_ROOT_EMMC the kernel reads it itself) */
	uint64_t sys_size = 0;
	if (!XNU_ROOT_EMMC) {
		if (pi.system_size) {
			/*
			 * The payload carries a system image of its own ("system", mkpayload.py): a RAM
			 * boot on a board whose flash has no "xnusys" partition yet. Small images only --
			 * the whole window is XNU_MEM_SIZE -- but the root the kernel mounts is a real APFS
			 * container, with stage0 as /sbin/launchd, exactly as the flash boot's is.
			 */
			sys_size = pi.system_size;
			memcpy((void *)SYSTEM_PA, pi.system, sys_size);
			out("system image from the payload: ");
			out_dec((sys_size + 1023) / 1024);
			out(" KB at ");
			out_hex(SYSTEM_PA);
			out("\n");
		} else {
			sys_size = load_system_image();
		}
	}
	uint64_t sys_pa = sys_size ? SYSTEM_PA : 0;
	uint64_t sys_span = (sys_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
#if BISECT_AT == 9
	trace_tag("R3 copies done");
	bisect_park();
#endif

	/*
	 * The CONNSYS ROM patches go next, in one table the kernel finds through consys_fw_pa=.
	 * The table is 72 bytes, so the first file starts at the next 64-byte boundary; every file
	 * is 16-aligned.
	 */
	uint64_t fw_pa = 0;
	uint64_t next_pa = sys_size ? sys_pa + sys_span : rd_pa + rd_size;

	if (pi.firmware[0] || pi.firmware[1] || pi.firmware[2] || pi.firmware[3] || pi.firmware[4]) {
		struct fw_table *ft = (struct fw_table *)((next_pa + 15) & ~15ull);
		uint64_t blob = ((uint64_t)(ft + 1) + 63) & ~63ull;
		uint32_t count = 0;

		memset(ft, 0, sizeof(*ft));
		ft->magic = FW_TABLE_MAGIC;
		out("firmware: table at ");
		out_hex((uint64_t)(uintptr_t)ft);
		out(", blobs from ");
		out_hex(blob);
		out("\n");
		for (unsigned i = 0; i < 5; i++) {
			if (!pi.firmware[i]) {
				continue;
			}
			if (pi.firmware_size[i] <= 48) {
				out("firmware: ");
				out(firmware_names[i]);
				out(" is too short, left out\n");
				continue;
			}
			ft->entry[count].id = i + 1;
			ft->entry[count].pa = (uint32_t)blob;
			ft->entry[count].size = pi.firmware_size[i];
			out("firmware: copying ");
			out(firmware_names[i]);
			out(" from ");
			out_hex((uint64_t)(uintptr_t)pi.firmware[i]);
			out(" to ");
			out_hex(blob);
			out("\n");
			memcpy((void *)blob, pi.firmware[i], pi.firmware_size[i]);
			out("firmware: ");
			out(firmware_names[i]);
			out(" ");
			out_dec(pi.firmware_size[i]);
			out(" B at ");
			out_hex(blob);
			out("\n");
			blob = (blob + pi.firmware_size[i] + 15) & ~15ull;
			count++;
		}
		if (count) {
			ft->count = count;
			fw_pa = (uint64_t)(uintptr_t)ft;
			next_pa = blob;
			out("firmware table: ");
			out_dec(count);
			out(" file(s) at ");
			out_hex(fw_pa);
			out("\n");
		}
	}
	uint64_t dt_pa = (next_pa + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint32_t dt_len = build_device_tree(dt_pa, rd_pa, rd_size, sys_pa, sys_span);
	out("dt: ");
	out_dec(dt_len);
	out(" bytes at ");
	out_hex(dt_pa);
	out("\n");
#if BISECT_AT == 10
	trace_tag("R4 dt built");
	bisect_park();
#endif
	uint64_t ba_pa = (dt_pa + dt_len + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t top = ba_pa + PAGE_SIZE_MAX;

	struct boot_args *ba = (struct boot_args *)ba_pa;
	memset(ba, 0, sizeof(*ba));
	ba->revision = 2;
	ba->version = 2;
	ba->physBase = XNU_PHYS_BASE;
	ba->virtBase = KERNEL_VIRT_BASE;
	ba->memSize = XNU_MEM_SIZE;
	ba->memSizeActual = XNU_MEM_SIZE;
	ba->topOfKernelData = top;
	ba->deviceTreeP = dt_pa - XNU_SLIDE;
	ba->deviceTreeLength = dt_len;
	ba->video.v_baseAddr = fb_base;
	ba->video.v_display = XNU_VERBOSE ? 0 : 1; /* 0: the kernel's text console, 1: for iOS to draw */
	ba->video.v_rowBytes = fb_pitch;
	ba->video.v_width = PANEL_W;
	ba->video.v_height = PANEL_H;
	ba->video.v_depth = 32;
	memcpy(ba->commandLine, XNU_BOOT_ARGS, sizeof(XNU_BOOT_ARGS));
	uint32_t used = sizeof(XNU_BOOT_ARGS) - 1;
	/* the kernel's version, for sysctl kern.hakios.version and its log, as xnuloader gives it (one word) */
	if (pi.kernel_version != NULL) {
		static const char prefix[] = " hakios_kver=";
		uint32_t len = 0;

		while (pi.kernel_version[len] != 0 && pi.kernel_version[len] != ' ' && len < 128) {
			len++;
		}
		if (used + sizeof(prefix) - 1 + len < BOOT_LINE_LENGTH) {
			memcpy(ba->commandLine + used, prefix, sizeof(prefix) - 1);
			memcpy(ba->commandLine + used + sizeof(prefix) - 1, pi.kernel_version, len);
			used += sizeof(prefix) - 1 + len;
			ba->commandLine[used] = 0;
			out("kernel.ver=");
			for (uint32_t i = 0; i < len; i++) {
				out_putc(pi.kernel_version[i]);
			}
			out("\n");
		}
	}
	if (fw_pa != 0) {
		used = boot_arg_hex(ba->commandLine, used, "consys_fw_pa", fw_pa);
	}

	out("md0 ");
	out_hex(sys_size ? sys_pa : rd_pa);
	out(sys_size ? " (the system image), md1 " : XNU_ROOT_EMMC ? " is none: md1 (root.packfs), the system image on the eMMC" :
	    " (root.packfs only)");
	if (sys_size) {
		out_hex(rd_pa);
	}
	out("\nboot-args: ");
	out(ba->commandLine);
	out("\nframebuffer ");
	out_hex(fb_base);
	out(" pitch ");
	out_dec(fb_pitch);
	out(", XNU memory ");
	out_hex(XNU_PHYS_BASE);
	out("+");
	out_hex(XNU_MEM_SIZE);
	out("\n");
#if !SKIP_DISPLAY
	display_alpha_off();
#endif

	if (XNU_WDT_SECONDS) {
		uint32_t t = XNU_WDT_SECONDS > 31 ? 31 : XNU_WDT_SECONDS;
		wr32(TOPRGU_LENGTH, ((t * 32768u / 512u) << 5) | 0x8u);
		wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
		wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);
		out("watchdog: back to Android in ");
		out_dec(t);
		out(" s\n");
	}
	/* The timers XNU will use: a virtual counter offset by EL2 (MediaTek's GenieZone) would
	 * leave its deadlines forever in the future, and the kernel idle with nothing to wake it. */
	{
		uint64_t pct, vct, frq, kctl, pfr0;
		__asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntvct_el0; mrs %2, cntfrq_el0;"
		    "mrs %3, cntkctl_el1; mrs %4, id_aa64pfr0_el1"
		    : "=r"(pct), "=r"(vct), "=r"(frq), "=r"(kctl), "=r"(pfr0));
		out("timers: CNTPCT ");
		out_hex(pct);
		out(" CNTVCT ");
		out_hex(vct);
		out(" delta ");
		out_hex(pct - vct);
		out(" CNTFRQ ");
		out_dec(frq);
		out(" CNTKCTL ");
		out_hex(kctl);
		out(" EL2 ");
		out_dec((pfr0 >> 8) & 0xf);
		out("\n");
	}

	{
		uint32_t mhz = cpu_mhz();

		out("this core is running at ");
		if (mhz) {
			out_dec(mhz);
			out(" MHz\n");
		} else {
			out("a speed its cycle counter will not say\n");
		}
	}

	/* must happen on the core the kernel runs on, and before it sets its GIC up */
	gic_fix_eoimode();
#if TIMER_PROBE
	timer_probe();
#endif
	watcher_start();
	/*
	 * The touch screen, while there is still a console to complain to. The controller has to be
	 * handed its firmware before anything can read a finger out of it, and the kernel is a bad
	 * place to do it from: it would have to carry those hundred kilobytes itself, and it comes
	 * up long after the chip has forgotten them.
	 */
	touch_bring_up();
	big_cores_clock();
	/*
	 * Nothing of ours is left on the panel: iOS paints only what it draws, and where it does not
	 * reach, what LK wrote there stays -- its "Orange State: your device has been unlocked"
	 * showed through the home screen.
	 */
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	for (uint64_t at = fb_base; at < fb_base + (uint64_t)PANEL_H * fb_pitch; at += 64) {
		__asm__ volatile("dc cvac, %0" : : "r"(at));
	}
	__asm__ volatile("dsb sy");
	/*
	 * The log lives in XNU's BSS, and DRAM keeps its bytes across a reset: a hang from an
	 * earlier run could leave a length and characters this run never wrote, and the next
	 * boot's rescue would show them as if they were this run's. Zero the state, then make
	 * the marker the last write before the kernel, so that RUNNING means the jump happened.
	 */
	if (s.log_len) {
		wr32(kva_to_pa(s.log_len), 0);
	}
	if (s.log_ring_at) {
		wr32(kva_to_pa(s.log_ring_at), 0);
	}
	if (s.log_wrapped) {
		*(volatile uint8_t *)kva_to_pa(s.log_wrapped) = 0;
	}
	out("Jumping to XNU...\n");
#if TRACE_TAGS
	trace_tag("P3 before jump");
#endif
#if TRACE_STOP
#if BISECT_AT == 4
	bisect_park();
#else
	for (;;) {
		__asm__ volatile("wfe");
	}
#endif
#endif
	marker_set(MARK_RUNNING);
	if (XNU_IMAGE_EPOCH || XNU_RETURN_VIA_WATCHER) {
		marker_flush();
	}
	jump_to_kernel(kva_to_pa(entry_va), ba_pa);
	__builtin_unreachable();
}

#if MSDC_TEST
/*
 * Can we read the phone's eMMC with what LK left set up? Checked against bytes we know: the GPT
 * header at block 1 ("EFI PART") and the start of boot_a, which holds the image this very
 * program came from ("ANDROID!"). Reads only.
 */
static void msdc_dump(const char *name, uint64_t lba, const uint8_t *b, int ok)
{
	out(name);
	out(" lba ");
	out_hex(lba);
	if (!ok) {
		out(": FAILED at ");
		out(msdc_last.what);
		out(", status ");
		out_hex(msdc_last.status);
		out("\n");
		return;
	}
	out(": ");
	for (int i = 0; i < 16; i++) {
		out_hex(b[i]);
		out_putc(' ');
	}
	out(" |");
	for (int i = 0; i < 24; i++) {
		out_putc(b[i] >= 0x20 && b[i] < 0x7f ? (char)b[i] : '.');
	}
	out("|\n");
}

/*
 * The SD card slot (MSDC1). LK never touches it, so its clock may be gated and the card
 * unpowered (vmmc = MT6358 VMCH, vqmmc = ldo_vmc, both over PWRAP). This only looks: it reads
 * MSDC1's registers and tries the first commands of the SD sequence. If the card answers, the
 * rails and clocks are already on and no PMIC work is needed; if nothing answers, they are not.
 */
static void msdc1_probe(void)
{
	uint32_t resp;
	int ok;

	msdc_base = MSDC1_BASE;
	out("\nSD slot (MSDC1) as LK leaves it: CFG ");
	out_hex(rd32(MSDC1_BASE + MSDC_CFG));
	out(" PS ");
	out_hex(rd32(MSDC1_BASE + MSDC_PS));
	out(" SDC_CFG ");
	out_hex(rd32(MSDC1_BASE + SDC_CFG));
	out(" STS ");
	out_hex(rd32(MSDC1_BASE + SDC_STS));
	out(" INT ");
	out_hex(rd32(MSDC1_BASE + MSDC_INT));
	out("\n");
	if (rd32(MSDC1_BASE + MSDC_CFG) == 0 && rd32(MSDC1_BASE + MSDC_PS) == 0) {
		out("  all zero: the controller looks unclocked\n");
	}

	/* CMD0 (go idle, no answer), then CMD8 (which voltages do you take, R7) */
	wr32(MSDC1_BASE + MSDC_INT, rd32(MSDC1_BASE + MSDC_INT));
	msdc_int_seen = 0;
	wr32(MSDC1_BASE + SDC_ARG, 0);
	wr32(MSDC1_BASE + SDC_CMD, CMD_OPC(0));
	msdc_wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "CMD0");
	dbg_delay_ms(10);

	wr32(MSDC1_BASE + SDC_ARG, 0x1aa);
	wr32(MSDC1_BASE + SDC_CMD, CMD_OPC(8) | CMD_RSP_R1);
	ok = msdc_wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "CMD8");
	resp = rd32(MSDC1_BASE + SDC_RESP0);
	out("  CMD8 (interface condition): ");
	if (ok) {
		out("answered ");
		out_hex(resp);
		out(resp == 0x1aa ? " -- an SD card is powered and listening" : "");
	} else {
		out("no answer (");
		out(msdc_last.what);
		out(", status ");
		out_hex(msdc_last.status);
		out(") -- the slot needs its clock and power set up");
	}
	out("\n");
	msdc_base = MSDC0_BASE;
}

static void msdc_self_test(void)
{
	static uint8_t buf[4096] __attribute__((aligned(16)));
	const uint64_t boot_a_lba = 0xf5000; /* from LK's partition table */
	int ok;

	/* a hang in here must not keep the phone: the watchdog brings Android back */
	wr32(TOPRGU_LENGTH, ((31u * 32768u / 512u) << 5) | 0x8u);
	wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
	wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);

	out("eMMC (MSDC0) as LK left it: CFG ");
	out_hex(rd32(MSDC0_BASE + MSDC_CFG));
	out(" PS ");
	out_hex(rd32(MSDC0_BASE + MSDC_PS));
	out(" SDC_CFG ");
	out_hex(rd32(MSDC0_BASE + SDC_CFG));
	out(" STS ");
	out_hex(rd32(MSDC0_BASE + SDC_STS));
	out(" INT ");
	out_hex(rd32(MSDC0_BASE + MSDC_INT));
	out("\n");

	/* the card's state, before touching the data lines at all */
	if (msdc_wait_idle()) {
		wr32(MSDC0_BASE + MSDC_INT, rd32(MSDC0_BASE + MSDC_INT));
		wr32(MSDC0_BASE + SDC_ARG, 1u << 16); /* RCA 1, as LK sets it */
		wr32(MSDC0_BASE + SDC_CMD, CMD_OPC(MMC_SEND_STATUS) | CMD_RSP_R1);
		ok = msdc_wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "status");
		out("CMD13 (card status): ");
		if (ok) {
			out_hex(rd32(MSDC0_BASE + SDC_RESP0));
		} else {
			out("failed at ");
			out(msdc_last.what);
			out(" status ");
			out_hex(msdc_last.status);
		}
		out("\n");
	}

	memset(buf, 0, sizeof(buf));
	ok = msdc_read(1, 1, buf);
	msdc_dump("GPT header ", 1, buf, ok);

	memset(buf, 0, sizeof(buf));
	ok = msdc_read(boot_a_lba, 1, buf);
	msdc_dump("boot_a     ", boot_a_lba, buf, ok);

	memset(buf, 0, sizeof(buf));
	ok = msdc_read(boot_a_lba, 8, buf);
	out("boot_a 8 blocks: ");
	if (ok) {
		uint32_t ksize = *(volatile uint32_t *)(buf + 8);
		out(buf[0] == 'A' ? "ANDROID! kernel_size " : "NOT a boot image, ");
		out_hex(ksize);
		out(", block 7 starts ");
		for (int i = 0; i < 8; i++) {
			out_hex(buf[7 * 512 + i]);
			out_putc(' ');
		}
	} else {
		out("FAILED at ");
		out(msdc_last.what);
		out(" status ");
		out_hex(msdc_last.status);
	}
	out("\n");

	/* How fast, how far, and is what comes back right: a checksum of 4 MB of boot_a, which
	 * is the image this program was flashed in, so the host can check it (tools/msdc-test.sh). */
	for (uint32_t blocks = 256; blocks <= 8192; blocks *= 4) {
		const uint64_t at = 0xa0000000ULL;
		uint64_t total = 4u * 1024 * 1024, t0, t1, f = dbg_freq();
		uint32_t rounds = (uint32_t)(total / (blocks * 512));
		uint32_t sum = 0;
		int fine = 1;

		t0 = dbg_ticks();
		for (uint32_t r = 0; r < rounds && fine; r++) {
			fine = msdc_read(boot_a_lba + (uint64_t)r * blocks, blocks, (void *)at);
			for (uint32_t i = 0; fine && i < blocks * 512 / 4; i++) {
				sum = sum * 31u + *(volatile uint32_t *)(at + 4 * i);
			}
		}
		t1 = dbg_ticks();
		out("read 4 MB in ");
		out_dec(blocks);
		out("-block chunks: ");
		if (!fine) {
			out("FAILED at ");
			out(msdc_last.what);
			out(" status ");
			out_hex(msdc_last.status);
		} else {
			out_dec((t1 - t0) * 1000 / f);
			out(" ms, ");
			out_dec(total * f / ((t1 - t0) ? (t1 - t0) : 1) / 1024 / 1024);
			out(" MB/s (the checksum takes part of that), sum ");
			out_hex(sum);
		}
		out("\n");
	}
	msdc1_probe();
}
#endif /* MSDC_TEST */


#if TOUCH_PROBE && BOARD_TOUCH_TCM
/*
 * Room for the firmware and the fourteen header bytes in front of it: plain DRAM that nothing
 * else keeps. The loader's image ends before 0x400c0000, XNU's log ring sits at 0x47b1c9c0 and
 * ramoops at 0x4d0e0000, and DRAM reaches well past this. Growing the loader instead would walk
 * it into the 256 KB chainboot gives it.
 */

/* What an identify report says about itself: the mode it is in, which part it is, which build. */
static void touch_say_identify(const uint8_t *buf, uint32_t got)
{
	if (got < 2) {
		out("  too short to say anything\n");
		return;
	}
	out("  mode ");
	out_hex(buf[1]);
	out(" (");
	out(buf[1] == TCM_MODE_ROMBOOT ? "the ROM bootloader, no firmware" :
	    buf[1] == TCM_MODE_HOSTDOWNLOAD ? "running what it was given" :
	    buf[1] == TCM_MODE_APPLICATION ? "running its application" : "something else");
	out("), part ");
	for (uint32_t i = 2; i < got && i < 18; i++) {
		out_putc(buf[i] >= 0x20 && buf[i] < 0x7f ? (char)buf[i] : ' ');
	}
	if (got >= 22) {
		out(", build ");
		out_hex((uint32_t)buf[18] | ((uint32_t)buf[19] << 8) |
		    ((uint32_t)buf[20] << 16) | ((uint32_t)buf[21] << 24));
	}
	out("\n");
}

/*
 * Wait for the chip to speak, and only then listen.
 *
 * After the go command the chip restarts into the firmware and introduces itself unasked, so
 * there is nothing to ask for and nothing to gain by clocking at it meanwhile -- reading a chip
 * that is not ready only puts its SPI side out of step. So this watches the interrupt line and
 * reads one message each time it goes low, printing whatever comes, until an identify report
 * arrives or the patience runs out. Returns the mode it found, or 0.
 */
static uint8_t touch_wait_identify(uint32_t patience_ms)
{
	static uint8_t buf[320];
	uint8_t code = 0;
	uint32_t got = 0, waited = 0;
	int heard = 0;

	while (waited < patience_ms) {
		if (!tcm_irq()) {
			dbg_delay_ms(10);
			waited += 10;
			continue;
		}
		heard = 1;
		out("  after ");
		out_hex(waited);
		out(" ms: ");
		if (tcm_read(&code, buf, sizeof(buf), &got) != 1) {
			out("the interrupt was up but the message was not readable (");
			out_hex(code);
			out(")\n");
			dbg_delay_ms(20);
			waited += 20;
			continue;
		}
		out("code ");
		out_hex(code);
		out(", ");
		out_hex(got);
		out(" bytes\n");
		if (code == TCM_REPORT_IDENTIFY) {
			touch_say_identify(buf, got);
			return got >= 2 ? buf[1] : 0;
		}
	}
	out(heard ? "  nothing more\n" : "  the interrupt line never went low\n");
	return 0;
}

/*
 * Bits out of a touch report, least significant first within each byte and on across the bytes,
 * which is how the chip packs them (touch_get_report_data in the driver).
 */
static uint32_t touch_bits(const uint8_t *buf, uint32_t at, uint32_t bits)
{
	uint32_t v = 0;

	for (uint32_t i = 0; i < bits; i++) {
		uint32_t bit = at + i;

		v |= (uint32_t)((buf[bit / 8] >> (bit % 8)) & 1u) << i;
	}
	return v;
}

/*
 * What a touch report holds, from the layout the chip itself describes when asked with 0x25:
 *
 *   0x0f 0x01   the capacitive buttons, one bit
 *   0x04        pad to the next byte, so the first byte is theirs alone
 *   0x01        and then, for each finger it can see:
 *   0x06 0x04     which finger      4 bits
 *   0x07 0x04     what it is        4 bits (0 lifted, 1 a finger, 2 a gloved one)
 *   0x08 0x0c     x                12 bits
 *   0x09 0x0c     y                12 bits
 *   0x0a 0x08     pressure          8 bits
 *   0x0b 0x08     width across      8 bits
 *   0x0c 0x08     width down        8 bits
 *   0x0d 0x10     column            16 bits
 *   0x0e 0x10     row               16 bits
 *   0x03 0x00   end of the list, end of the layout
 *
 * Eighty-eight bits a finger, and the report is as long as it has fingers to talk about.
 */
#define TOUCH_FINGER_BITS   88

static int touch_say_report(const uint8_t *buf, uint32_t got)
{
	uint32_t at = 8;                                /* the button byte comes first */
	int fingers = 0;

	while (at + TOUCH_FINGER_BITS <= got * 8) {
		uint32_t which = touch_bits(buf, at, 4);
		uint32_t kind = touch_bits(buf, at + 4, 4);
		uint32_t x = touch_bits(buf, at + 8, 12);
		uint32_t y = touch_bits(buf, at + 20, 12);
		uint32_t pressure = touch_bits(buf, at + 32, 8);

		at += TOUCH_FINGER_BITS;
		if (kind == 0) {
			continue;                       /* that finger has lifted */
		}
		out("  finger ");
		out_hex(which);
		out(" at ");
		out_hex(x);
		out(",");
		out_hex(y);
		out(" pressure ");
		out_hex(pressure);
		out("\n");
		fingers++;
	}
	return fingers;
}

/*
 * Is the touch screen reachable from here, and can it be made to run? The controller keeps its
 * firmware in RAM and loses it at every reset, so Android sends it afresh at every boot and so
 * must we. This walks that same sequence, printing what the chip says at each step: reset into
 * the ROM bootloader, the image as one message, the pause, the go command, and then listen until
 * it introduces itself with the mode it reached.
 */
static void touch_probe(void)
{
	static uint8_t buf[320];
	uint8_t code = 0, mode;
	uint32_t got = 0;
	int r;

	/*
	 * The clock gates of the infra bus (Linux clk-mt6768.c): a bit set in a status register
	 * means that clock is held off. SPI2's is one of them, so open all four registers' worth --
	 * opening a gate only lets a clock run, it tells nothing to do anything.
	 */
	static const uint32_t gate_clr[4] = { 0x8c, 0xa8, 0xc4, 0x84 };

	for (int i = 0; i < 4; i++) {
		wr32(INFRACFG_BASE + gate_clr[i], 0xffffffffu);
	}
	__asm__ volatile("dsb sy");
	touch_clk_cfg2 = rd32(TOPCKGEN_BASE + CLK_CFG_2);
	touch_clk_cfg2_seen = 1;
	spi_pins_to_spi2();
	spi_setup();
	out("\nSPI2: pins ");
	out_hex(rd32(GPIO_BASE + GPIO_MODE3));
	out(", clock mux ");
	out_hex(rd32(TOPCKGEN_BASE + CLK_CFG_2));
	out(", interrupt ");
	out(tcm_irq() ? "asserted\n" : "idle\n");

	/*
	 * A reset first, so the chip is where the sequence expects it however the reboot left it,
	 * and it answers a reset by introducing itself.
	 */
	tcm_reset();
	r = tcm_read_patiently(&code, buf, sizeof(buf), &got);
	if (r != 1) {
		out("nothing after a reset (");
		out_hex(code);
		out(")\n");
		return;
	}
	out("after a reset: code ");
	out_hex(code);
	out("\n");
	touch_say_identify(buf, got);
	if (got < 2 || buf[1] != TCM_MODE_ROMBOOT) {
		out("not the ROM bootloader, so there is nothing to send\n");
		return;
	}

	/*
	 * The message, laid out whole in DRAM so it can go out in one breath: the command, its two
	 * length bytes, the fourteen of header, and the image. Read it back afterwards, because an
	 * address that is not really ours would turn the download into noise.
	 */
	uint8_t *message = (uint8_t *)TOUCH_STAGE;
	uint32_t total = TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER + TOUCH_FW_SIZE, bad = 0;

	memcpy(message + TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER, touch_fw, TOUCH_FW_SIZE);
	for (uint32_t i = 0; i < TOUCH_FW_SIZE; i++) {
		if (message[TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER + i] != touch_fw[i]) {
			bad++;
		}
	}
	if (bad) {
		out("the staged image came back wrong in ");
		out_hex(bad);
		out(" bytes, so that DRAM is not ours\n");
		return;
	}

	out("sending ");
	out_hex(total);
	out(" bytes in one transfer\n");
	tcm_load_firmware(message);
	r = tcm_read_patiently(&code, buf, sizeof(buf), &got);
	out("  answered ");
	if (r == 1) {
		out_hex(code);
		out(code == TCM_STATUS_OK ? " (taken)" : " (not a plain yes)");
		out(", ");
		out_hex(got);
		out(" bytes:");
		for (uint32_t k = 0; k < got && k < 8; k++) {
			out_putc(' ');
			out_hex(buf[k]);
		}
		if (code == TCM_STATUS_OK && got >= 2) {
			out(", blocks written ");
			out_hex((uint32_t)buf[0] | ((uint32_t)buf[1] << 8));
			out(" of ");
			out_hex(TOUCH_FW_SIZE / 16);
		}
	} else {
		out("nothing");
	}
	out("\n");

	out("go: ");
	tcm_run_firmware();
	mode = touch_wait_identify(3000);
	if (mode == TCM_MODE_APPLICATION || mode == TCM_MODE_HOSTDOWNLOAD) {
		out("the firmware is up\n");
	} else {
		out("it did not come up\n");
		return;
	}

	/* What it can do, and how it will lay out a touch report. */
	static const uint8_t asks[2] = { TCM_CMD_GET_APP_INFO, TCM_CMD_GET_REPORT_CONF };

	for (int i = 0; i < 2; i++) {
		if (!tcm_write(asks[i], 0, 0, 0, 0)) {
			continue;
		}
		/*
		 * The chip pushes reports of its own between answers -- a status report, a touch --
		 * and those are not what was asked for, so read past them.
		 */
		for (int skip = 0; skip < 4; skip++) {
			r = tcm_read_patiently(&code, buf, sizeof(buf), &got);
			if (r != 1 || code < 0x10) {
				break;
			}
			out("  (a report on the way: code ");
			out_hex(code);
			out(")\n");
		}
		out("answer to ");
		out_hex(asks[i]);
		out(": code ");
		out_hex(code);
		out(", ");
		out_hex(got);
		out(" bytes:");
		for (uint32_t k = 0; k < got && k < 48; k++) {
			out_putc(' ');
			out_hex(buf[k]);
		}
		out("\n");
	}

	/*
	 * Ask for touch reports. The phone's driver leaves this to the chip's own configuration and
	 * the log shows it never sending the command, but asking costs one message and a chip that
	 * was already reporting does not mind being told again.
	 */
	{
		uint8_t which = TCM_REPORT_TOUCH;

		out("asking for touch reports: ");
		if (tcm_write(TCM_CMD_ENABLE_REPORT, &which, 1, 0, 0) &&
		    tcm_read_patiently(&code, buf, sizeof(buf), &got) == 1) {
			out("code ");
			out_hex(code);
		} else {
			out("no answer");
		}
		out("\n");
	}

	/*
	 * And now the thing itself: a finger on the glass, and whether the chip says so.
	 */
	out("\n>>> TOUCH THE SCREEN NOW -- forty-five seconds <<<\n\n");

	uint32_t fingers = 0, reports = 0;

	for (uint32_t waited = 0; waited < 45000; waited += 5) {
		if (!tcm_irq()) {
			dbg_delay_ms(5);
			continue;
		}
		if (tcm_read(&code, buf, sizeof(buf), &got) != 1) {
			dbg_delay_ms(5);
			waited += 5;
			continue;
		}
		if (code != TCM_REPORT_TOUCH) {
			out("  (code ");
			out_hex(code);
			out(")\n");
			continue;
		}
		reports++;
		fingers += (uint32_t)touch_say_report(buf, got);
	}
	out("\nheard ");
	out_hex(reports);
	out(" reports, ");
	out_hex(fingers);
	out(" of them with a finger on the glass\n");
}
/*
 * Android's driver expects this chip where a power-on leaves it: in its ROM bootloader, with the
 * bus as the preloader set it. Finding anything else it gives up on the touch screen for that
 * whole boot -- "Failed to detect the sensor" -- and the phone comes up unable to be touched. So
 * a probe that has started firmware in the chip, or borrowed its pins, puts both back before
 * Android runs.
 */
static void touch_hand_back(void)
{
	if (touch_clk_cfg2_seen) {
		uint32_t mask = SPI_SEL_FIELD | SPI_SEL_PDN;

		wr32(TOPCKGEN_BASE + CLK_CFG_2_SET, touch_clk_cfg2 & mask);
		wr32(TOPCKGEN_BASE + CLK_CFG_2_CLR, ~touch_clk_cfg2 & mask);
	}
	spi_pins_to_spi2();
	__asm__ volatile("dsb sy");
	tcm_reset();
}
#endif /* TOUCH_PROBE && BOARD_TOUCH_TCM */

/* ---- choosing what to boot ---- */

/*
 * Android unless asked for XNU, once. The keypad's state registers change by themselves (a scan
 * pattern), so keys are not used. The request is a line written to /dev/pmsg0 under Android
 * (tools/boot-xnu.sh): ramoops keeps it in its pmsg zone across the reboot, where this finds it
 * and wipes it, so the boot after XNU is Android again.
 */
static const char boot_xnu_flag[] = "DARWIN-REDWOOD:BOOT-XNU";

/*
 * Whether Android left `flag` in the pmsg zone before rebooting, and if so wipe it, so it is taken
 * once: a run that hangs costs one reboot, after which the loader finds nothing and starts Android.
 */
static int pmsg_take(const char *flag, uint32_t n)
{
#if RAMOOPS_PMSG
	volatile struct ramoops_hdr *h = (volatile struct ramoops_hdr *)RAMOOPS_PMSG;
	volatile char *d = (volatile char *)(RAMOOPS_PMSG + sizeof(struct ramoops_hdr));
	uint32_t cap = RAMOOPS_PMSG_SIZE - sizeof(struct ramoops_hdr);
	int found = 0;

	if (h->sig != RAMOOPS_SIG || h->size > cap) {
		return 0;
	}
	for (uint32_t at = 0; at + n <= cap; at++) {
		uint32_t k = 0;
		while (k < n && d[at + k] == flag[k]) {
			k++;
		}
		if (k == n) {
			for (k = 0; k < n; k++) {
				d[at + k] = '-';
			}
			found = 1;
		}
	}
	return found;
#else
	/* No pmsg zone: nothing to take a request from. MENU_DEFAULT_XNU decides. */
	(void)flag;
	(void)n;
	return 0;
#endif
}

static int xnu_requested(void)
{
	return pmsg_take(boot_xnu_flag, sizeof(boot_xnu_flag) - 1);
}

static int boot_choice(void)
{
	int xnu = MENU_DEFAULT_XNU || xnu_requested();
	uint64_t screen = fbc.base;

	fbc.base = 0;
	dbg_puts(xnu ? "boot: Darwin / XNU (requested)\n" : "boot: Android\n");
	fbc.base = screen;
	fb_rect(0, 600, PANEL_W, 160, 0xff000000u);
	fbc.scale = 3;
	fbc.x = 48;
	fbc.y = 640;
	fbc.fg = xnu ? 0xff40ff40u : 0xffffffffu;
	for (const char *c = xnu ? "Booting Darwin / XNU" : "Booting Android"; *c; c++) {
		fbcon_putc(*c);
	}
	fbc.scale = 1;
	fbc.fg = 0xffffffffu;
	dbg_delay_ms(1000);
	return xnu;
}

#if GPU_PROBE
#if BOARD_MT6785
#include "mtkmali6785.h"
#else
#include "mtkmali.h"
#endif

static const char gpu_probe_flag[] = "DARWIN-REDWOOD:GPU-PROBE";

#if !BOARD_MT6785
static void say_mv(const char *name, int on, uint16_t selector)
{
	out(name);
	out(on ? " on at " : " off, set for ");
	out_dec(mt6358_millivolts(selector));
	out(" mV");
}
#endif /* !BOARD_MT6785 */

#if BOARD_MT6785
/*
 * Wake the GPU and ask it what it is. The PMIC's two GPU rails (VGPU, VSRAM_GPU) are left as the
 * preloader set them: on this SoC they are the MT6359's, not the MT6358 this loader reads for the
 * other board, and the vendor's own kernel finds them on. Whatever this switches on it switches
 * off again, and it puts mfg_sel back, so Android after it finds the GPU as it was.
 */
static void
gpu_probe_6785(void)
{
	uint32_t status, status2, clk_cfg3;
	int up = 0, stage = 0;

	status = rd32(SPM_BASE + SPM_PWR_STATUS);
	status2 = rd32(SPM_BASE + SPM_PWR_STATUS_2ND);
	clk_cfg3 = rd32(TOPCKGEN_BASE + CLK_CFG_3);
	out("SPM power status ");
	out_hex(status);
	out(" / ");
	out_hex(status2);
	out(", mfg_sel ");
	out_hex(clk_cfg3 & 0xffff);
	out(", bus protection ");
	out_hex(rd32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_STA1));
	out("\n");
	for (int i = 0; i < 6; i++) {
		if (status & mali_domains[i].status) {
			out("  ");
			out(mali_domains[i].name);
			out(" is on already; leaving the GPU alone\n");
			return;
		}
	}

	/* Put the MFG-only protection requests into a known state first (begonia_mali_probe.c,
	 * same SoC): LK leaves only part of them asserted. */
	out("asserting the MFG bus protection\n");
	wr32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_1_SET, MFG_PROT_STEP1);
	if (!mali_wait(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_1_STA1, MFG_PROT_STEP1, MFG_PROT_STEP1, 20)) {
		out("  step 1 did not assert; leaving the GPU alone\n");
		return;
	}
	wr32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_SET, MFG_PROT_STEP2);
	if (!mali_wait(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_STA1, MFG_PROT_STEP2, MFG_PROT_STEP2, 20)) {
		out("  step 2 did not assert; leaving the GPU alone\n");
		return;
	}

	out("mfg_sel to clk26m (26 MHz)\n");
	wr32(TOPCKGEN_BASE + CLK_CFG_3_CLR, MFG_SEL_FIELD | MFG_SEL_PDN);
	wr32(TOPCKGEN_BASE + CLK_CFG_3_SET, MFG_SEL_CLK26M << MFG_SEL_SHIFT);
	wr32(TOPCKGEN_BASE + CLK_CFG_UPDATE, MFG_SEL_UPDATE);
	__asm__ volatile("dsb sy");
	dbg_delay_us(10);
	out("  CLK_CFG_3 now ");
	out_hex(rd32(TOPCKGEN_BASE + CLK_CFG_3));
	out("\n");

	/* The SPM needs its project key and bus clock before a domain can be switched. */
	wr32(SPM_BASE + SPM_POWERON_CONFIG, SPM_POWER_ON_KEY);
	__asm__ volatile("dsb sy");

	for (up = 0; up < 6; up++) {
		const struct mali_domain *d = &mali_domains[up];

		out("  powering ");
		out(d->name);
		out(": ");
		if (!mali_domain_on(d, &stage)) {
			out("stalled at step ");
			out_dec((uint32_t)stage);
			out(", its control ");
			out_hex(rd32(SPM_BASE + d->con));
			out(", status ");
			out_hex(rd32(SPM_BASE + SPM_PWR_STATUS));
			out("\n");
			mali_domain_off(d);             /* whatever half of it did come up */
			break;
		}
		out("on\n");
		if (up == 1) {
			out("  opening the bus to the GPU block\n");
			mali_bus_open();
		}
	}
	if (up < 6) {
		goto power_off;
	}

	/* ---- inside the block ---- */
	out("mfgcfg clock gates ");
	out_hex(rd32(MFGCFG_BASE + MFG_CG_CON));
	wr32(MFGCFG_BASE + MFG_CG_CLR, MFG_CG_BG3D);
	__asm__ volatile("dsb sy");
	out(" -> ");
	out_hex(rd32(MFGCFG_BASE + MFG_CG_CON));
	out("\n");

	{
		uint32_t id = rd32(MALI_BASE + GPU_ID);
		uint32_t shaders = rd32(MALI_BASE + GPU_SHADER_PRESENT);
		uint32_t tiler = rd32(MALI_BASE + GPU_TILER_PRESENT);
		uint32_t l2 = rd32(MALI_BASE + GPU_L2_PRESENT);

		out("GPU_ID ");
		out_hex(id);
		out(": ");
		out(mali_name(id));
		out(" r");
		out_dec((id >> 12) & 0xf);
		out("p");
		out_dec((id >> 4) & 0xff);
		out("\n  L2 features ");
		out_hex(rd32(MALI_BASE + GPU_L2_FEATURES));
		out(", tiler ");
		out_hex(rd32(MALI_BASE + GPU_TILER_FEATURES));
		out(", memory ");
		out_hex(rd32(MALI_BASE + GPU_MEM_FEATURES));
		out(", MMU ");
		out_hex(rd32(MALI_BASE + GPU_MMU_FEATURES));
		out("\n  address spaces ");
		out_hex(rd32(MALI_BASE + GPU_AS_PRESENT));
		out(", job slots ");
		out_hex(rd32(MALI_BASE + GPU_JS_PRESENT));
		out(", threads ");
		out_dec(rd32(MALI_BASE + GPU_THREAD_MAX));
		out("\n  shader cores ");
		out_hex(shaders);
		out(", tiler ");
		out_hex(tiler);
		out(", L2 ");
		out_hex(l2);
		out("\n");

		/* A soft reset: what any driver does first, and the GPU answers it with an interrupt bit. */
		wr32(MALI_BASE + GPU_INT_MASK, 0);
		wr32(MALI_BASE + GPU_INT_CLEAR, 0xffffffffu);
		wr32(MALI_BASE + GPU_CMD, GPU_CMD_SOFT_RESET);
		out("soft reset: ");
		out(mali_wait(MALI_BASE + GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 100) ?
		    "done\n" : "NO ANSWER\n");
		wr32(MALI_BASE + GPU_INT_CLEAR, 0xffffffffu);

		/* Its parts, each asked to power up and watched until it says it is ready. */
		out("L2 power: ");
		wr32(MALI_BASE + GPU_L2_PWRON, l2);
		out(mali_wait(MALI_BASE + GPU_L2_READY, l2, l2, 50) ? "ready" : "NOT READY");
		out(", tiler: ");
		wr32(MALI_BASE + GPU_TILER_PWRON, tiler);
		out(mali_wait(MALI_BASE + GPU_TILER_READY, tiler, tiler, 50) ? "ready" : "NOT READY");
		out(", shader cores: ");
		wr32(MALI_BASE + GPU_SHADER_PWRON, shaders);
		out(mali_wait(MALI_BASE + GPU_SHADER_READY, shaders, shaders, 50) ? "ready" : "NOT READY");
		out(" (");
		out_hex(rd32(MALI_BASE + GPU_SHADER_READY));
		out(")\n");

		/* And back down, inside out. */
		wr32(MALI_BASE + GPU_SHADER_PWROFF, shaders);
		mali_wait(MALI_BASE + GPU_SHADER_READY, shaders, 0, 50);
		wr32(MALI_BASE + GPU_TILER_PWROFF, tiler);
		mali_wait(MALI_BASE + GPU_TILER_READY, tiler, 0, 50);
		wr32(MALI_BASE + GPU_L2_PWROFF, l2);
		mali_wait(MALI_BASE + GPU_L2_READY, l2, 0, 50);
	}
	wr32(MFGCFG_BASE + MFG_CG_SET, MFG_CG_BG3D);
	__asm__ volatile("dsb sy");

power_off:
	/* Everything that came up goes down again, the cores first and the bridge last. */
	while (up-- > 0) {
		const struct mali_domain *d = &mali_domains[up];

		if (up == 1 && !mali_bus_close()) {
			out("  the bus protection did not close; leaving MFG up\n");
			break;
		}
		out("  powering ");
		out(d->name);
		out(mali_domain_off(d) ? " off\n" : " off: NO ANSWER\n");
	}
	/* Put mfg_sel back: parent first, then the gate bit, then latch it. */
	wr32(TOPCKGEN_BASE + CLK_CFG_3_CLR, MFG_SEL_FIELD);
	wr32(TOPCKGEN_BASE + CLK_CFG_3_SET, clk_cfg3 & MFG_SEL_FIELD);
	if (clk_cfg3 & MFG_SEL_PDN) {
		wr32(TOPCKGEN_BASE + CLK_CFG_3_SET, MFG_SEL_PDN);
	} else {
		wr32(TOPCKGEN_BASE + CLK_CFG_3_CLR, MFG_SEL_PDN);
	}
	wr32(TOPCKGEN_BASE + CLK_CFG_UPDATE, MFG_SEL_UPDATE);
	__asm__ volatile("dsb sy");
	out("GPU probe done\n");
}
#endif /* BOARD_MT6785 */

/*
 * Wake the GPU and ask it what it is. Each step names what it is about to touch before touching
 * it, so if one hangs the panel keeps its last line; and whatever this switches on it switches
 * off again before Android runs, which expects the GPU as the preloader left it.
 */
static void
gpu_probe(void)
{
#if BOARD_MT6785
	gpu_probe_6785();
#else
	uint16_t hwcid = 0, vgpu_con = 0, vgpu_dbg = 0, vgpu_sel = 0, vsram_con = 0, vsram_dbg = 0, vsram_sel = 0;
	int we_lit_vgpu = 0, we_lit_vsram = 0, up = 0, stage = 0;
	uint32_t status, status2, clk_cfg1;

	/* ---- the rails ---- */
	out("PMIC: ");
	if (!pwrap_read(MT6358_HWCID, &hwcid)) {
		out("the wrapper does not answer (WACS2_EN ");
		out_hex(rd32(PWRAP_BASE + PWRAP_WACS2_EN));
		out(")\n");
		return;
	}
	out("chip ");
	out_hex(hwcid);
	out("\n  ");
	pwrap_read(MT6358_BUCK_VGPU_CON0, &vgpu_con);
	pwrap_read(MT6358_BUCK_VGPU_DBG1, &vgpu_dbg);
	pwrap_read(MT6358_BUCK_VGPU_ELR0, &vgpu_sel);
	pwrap_read(MT6358_LDO_VSRAM_GPU_CON0, &vsram_con);
	pwrap_read(MT6358_LDO_VSRAM_GPU_DBG1, &vsram_dbg);
	pwrap_read(MT6358_LDO_VSRAM_CON3, &vsram_sel);
	say_mv("VGPU", vgpu_dbg & 1, vgpu_sel);
	out(", ");
	say_mv("VSRAM_GPU", vsram_dbg & 1, vsram_sel);
	out("\n");

	/*
	 * A rail that is off is switched on at the voltage it is already set for -- but only a
	 * voltage a GPU can sensibly run at: nothing here chooses one.
	 */
	if (!(vsram_dbg & 1) || !(vgpu_dbg & 1)) {
		uint32_t mv_gpu = mt6358_millivolts(vgpu_sel), mv_sram = mt6358_millivolts(vsram_sel);

		if (mv_gpu < 575 || mv_gpu > 900 || mv_sram < 750 || mv_sram > 1000) {
			out("  a rail is off and set for a voltage I will not switch on: stopping\n");
			return;
		}
		if (!(vsram_dbg & 1)) {
			out("  switching VSRAM_GPU on\n");
			pwrap_write(MT6358_LDO_VSRAM_GPU_CON0, vsram_con | 1);
			we_lit_vsram = 1;
		}
		if (!(vgpu_dbg & 1)) {
			out("  switching VGPU on\n");
			pwrap_write(MT6358_BUCK_VGPU_CON0, vgpu_con | 1);
			we_lit_vgpu = 1;
		}
		dbg_delay_ms(2);
		pwrap_read(MT6358_BUCK_VGPU_DBG1, &vgpu_dbg);
		pwrap_read(MT6358_LDO_VSRAM_GPU_DBG1, &vsram_dbg);
		out("  now VGPU ");
		out(vgpu_dbg & 1 ? "on" : "STILL OFF");
		out(", VSRAM_GPU ");
		out(vsram_dbg & 1 ? "on" : "STILL OFF");
		out("\n");
		if (!(vgpu_dbg & 1) || !(vsram_dbg & 1)) {
			goto rails_off;
		}
	}

	/*
	 * ---- the processor, as LK left it: read only ----
	 * The three CPU PLLs (Linux clk-mt6768.c: CON1 holds a 22-bit multiplier of 26 MHz / 2^14 and
	 * a power-of-two post divider in bits 24..26) and the two PMIC rails the clusters run on.
	 */
	{
		static const struct { const char *name; uint32_t con1; } plls[3] = {
			{ "ARMPLL (big)", 0x20c }, { "ARMPLL_L (little)", 0x21c }, { "CCIPLL (bus)", 0x22c },
		};
		uint16_t v11 = 0, v12 = 0, s11 = 0, s12 = 0;

		for (int i = 0; i < 3; i++) {
			uint32_t c = rd32(0x1000c000ULL + plls[i].con1);
			uint64_t mhz = (26ull * (c & 0x3fffffu)) >> 14;

			mhz >>= (c >> 24) & 7u;
			out(plls[i].name);
			out(": CON1 ");
			out_hex(c);
			out(" = ");
			out_dec((uint32_t)mhz);
			out(" MHz\n");
		}
		pwrap_read(0x139e, &v11);               /* VPROC11_DBG0: the voltage it is at */
		pwrap_read(0x141e, &v12);               /* VPROC12_DBG0 */
		pwrap_read(0x1b60, &s11);               /* VSRAM_PROC11_DBG0 (bits 14..8) */
		out("VPROC11 ");
		out_dec(mt6358_millivolts(v11));
		out(" mV, VPROC12 ");
		out_dec(mt6358_millivolts(v12));
		out(" mV, VSRAM_PROC11 ");
		out_dec(mt6358_millivolts((uint16_t)(s11 >> 8)));
		out(" mV\n");
		(void)s12;
	}

	/* ---- what the preloader left ---- */
	status = rd32(SPM_BASE + SPM_PWR_STATUS);
	status2 = rd32(SPM_BASE + SPM_PWR_STATUS_2ND);
	clk_cfg1 = rd32(TOPCKGEN_BASE + CLK_CFG_1);
	out("SPM power status ");
	out_hex(status);
	out(" / ");
	out_hex(status2);
	out(", mfg_sel ");
	out_hex(clk_cfg1 & 0xff);
	out(", bus protection ");
	out_hex(rd32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_STA1));
	out("\n");
	for (int i = 0; i < 4; i++) {
		if (status & mali_domains[i].status) {
			out("  ");
			out(mali_domains[i].name);
			out(" is on already; leaving the GPU alone\n");
			goto rails_off;
		}
	}

	/* ---- the clock, then the power ---- */
	out("mfg_sel to syspll_d3 (364 MHz)\n");
	wr32(TOPCKGEN_BASE + CLK_CFG_1_CLR, MFG_SEL_FIELD | MFG_SEL_PDN);
	wr32(TOPCKGEN_BASE + CLK_CFG_1_SET, MFG_SEL_SYSPLL_D3);
	__asm__ volatile("dsb sy");
	dbg_delay_us(10);

	for (up = 0; up < 4; up++) {
		const struct mali_domain *d = &mali_domains[up];

		out("  powering ");
		out(d->name);
		out(": ");
		if (!mali_domain_on(d, &stage)) {
			out("stalled at step ");
			out_dec((uint32_t)stage);
			out(", its control ");
			out_hex(rd32(SPM_BASE + d->con));
			out(", status ");
			out_hex(rd32(SPM_BASE + SPM_PWR_STATUS));
			out("\n");
			mali_domain_off(d);             /* whatever half of it did come up */
			break;
		}
		out("on\n");
		if (up == 1) {
			out("  opening the bus to the GPU block\n");
			mali_bus_open();
		}
	}
	if (up < 4) {
		goto power_off;
	}

	/* ---- inside the block ---- */
	out("mfgcfg clock gates ");
	out_hex(rd32(MFGCFG_BASE + MFG_CG_CON));
	wr32(MFGCFG_BASE + MFG_CG_CLR, MFG_CG_BG3D);
	__asm__ volatile("dsb sy");
	out(" -> ");
	out_hex(rd32(MFGCFG_BASE + MFG_CG_CON));
	out("\n");

	{
		uint32_t id = rd32(MALI_BASE + GPU_ID);
		uint32_t shaders = rd32(MALI_BASE + GPU_SHADER_PRESENT);
		uint32_t tiler = rd32(MALI_BASE + GPU_TILER_PRESENT);
		uint32_t l2 = rd32(MALI_BASE + GPU_L2_PRESENT);

		out("GPU_ID ");
		out_hex(id);
		out(": ");
		out(mali_name(id));
		out(" r");
		out_dec((id >> 12) & 0xf);
		out("p");
		out_dec((id >> 4) & 0xff);
		out("\n  L2 features ");
		out_hex(rd32(MALI_BASE + GPU_L2_FEATURES));
		out(", tiler ");
		out_hex(rd32(MALI_BASE + GPU_TILER_FEATURES));
		out(", memory ");
		out_hex(rd32(MALI_BASE + GPU_MEM_FEATURES));
		out(", MMU ");
		out_hex(rd32(MALI_BASE + GPU_MMU_FEATURES));
		out("\n  address spaces ");
		out_hex(rd32(MALI_BASE + GPU_AS_PRESENT));
		out(", job slots ");
		out_hex(rd32(MALI_BASE + GPU_JS_PRESENT));
		out(", threads ");
		out_dec(rd32(MALI_BASE + GPU_THREAD_MAX));
		out("\n  shader cores ");
		out_hex(shaders);
		out(", tiler ");
		out_hex(tiler);
		out(", L2 ");
		out_hex(l2);
		out("\n");

		/* A soft reset: what any driver does first, and the GPU answers it with an interrupt bit. */
		wr32(MALI_BASE + GPU_INT_MASK, 0);
		wr32(MALI_BASE + GPU_INT_CLEAR, 0xffffffffu);
		wr32(MALI_BASE + GPU_CMD, GPU_CMD_SOFT_RESET);
		out("soft reset: ");
		out(mali_wait(MALI_BASE + GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 100) ?
		    "done\n" : "NO ANSWER\n");
		wr32(MALI_BASE + GPU_INT_CLEAR, 0xffffffffu);

		/* Its parts, each asked to power up and watched until it says it is ready. */
		out("L2 power: ");
		wr32(MALI_BASE + GPU_L2_PWRON, l2);
		out(mali_wait(MALI_BASE + GPU_L2_READY, l2, l2, 50) ? "ready" : "NOT READY");
		out(", tiler: ");
		wr32(MALI_BASE + GPU_TILER_PWRON, tiler);
		out(mali_wait(MALI_BASE + GPU_TILER_READY, tiler, tiler, 50) ? "ready" : "NOT READY");
		out(", shader cores: ");
		wr32(MALI_BASE + GPU_SHADER_PWRON, shaders);
		out(mali_wait(MALI_BASE + GPU_SHADER_READY, shaders, shaders, 50) ? "ready" : "NOT READY");
		out(" (");
		out_hex(rd32(MALI_BASE + GPU_SHADER_READY));
		out(")\n");

		/*
		 * The first job. Address space 0 is put in identity mode -- no page tables yet, a
		 * GPU address is the physical one -- and slot 1 is given one job: write 0xc0ffee01
		 * into a word of DRAM that the processor cleared. The processor reading it back is
		 * the GPU's job manager, its MMU and its path to memory all working at once.
		 */
		{
			volatile uint32_t *job = (volatile uint32_t *)0x50000000ULL;
			volatile uint32_t *target = (volatile uint32_t *)0x50001000ULL;
			uint64_t as = MALI_BASE + AS0_BASE, js = MALI_BASE + JS_BASE(1);
			uint32_t raw;

			for (int i = 0; i < 16; i++) {
				job[i] = 0;
			}
			*target = 0;
			job[4] = (MALI_JOB_WRITE_VALUE << 1) | 1u;        /* 64-bit pointers */
			job[4] |= 1u << 16;                                /* job index 1 */
			job[8] = 0x50001000u;                              /* where */
			job[9] = 0;
			job[10] = MALI_WRITE_IMM32;                        /* what kind of value */
			job[12] = 0xc0ffee01u;                             /* the value */
			__asm__ volatile("dsb sy");

			wr32(as + AS_TRANSCFG_LO, AS_TRANSCFG_IDENTITY);
			wr32(as + AS_TRANSCFG_HI, 0);
			wr32(as + AS_MEMATTR_LO, 0x88888888u);
			wr32(as + AS_MEMATTR_HI, 0x88888888u);
			wr32(as + AS_COMMAND, AS_COMMAND_UPDATE);
			out("MMU address space 0 (identity): ");
			out(mali_wait(as + AS_STATUS, AS_STATUS_ACTIVE, 0, 50) ? "set\n" : "STILL BUSY\n");

			wr32(MALI_BASE + JOB_INT_MASK, 0);
			wr32(MALI_BASE + JOB_INT_CLEAR, 0xffffffffu);
			wr32(js + JS_HEAD_NEXT_LO, 0x50000000u);
			wr32(js + JS_HEAD_NEXT_HI, 0);
			wr32(js + JS_AFFINITY_NEXT_LO, shaders);
			wr32(js + JS_AFFINITY_NEXT_HI, 0);
			wr32(js + JS_CONFIG_NEXT, JS_CONFIG_AS0_FLUSHED);
			wr32(js + JS_COMMAND_NEXT, JS_COMMAND_START);
			mali_wait(MALI_BASE + JOB_INT_RAWSTAT, (1u << 1) | (1u << 17), 0xffffffffu, 100);
			raw = rd32(MALI_BASE + JOB_INT_RAWSTAT);
			out("job: interrupts ");
			out_hex(raw);
			out(", slot status ");
			out_hex(rd32(js + JS_STATUS));
			out(", MMU fault ");
			out_hex(rd32(as + AS_FAULTSTATUS));
			out(" at ");
			out_hex(rd32(as + AS_FAULTADDRESS_LO));
			out(", job's own status ");
			out_hex(job[0]);
			out("\n  the word the GPU was to write: ");
			out_hex(*target);
			out(*target == 0xc0ffee01u ? "  <- THE GPU RAN A JOB\n" : "  (not written)\n");
			wr32(MALI_BASE + JOB_INT_CLEAR, 0xffffffffu);
		}

		/* And back down, inside out. */
		wr32(MALI_BASE + GPU_SHADER_PWROFF, shaders);
		mali_wait(MALI_BASE + GPU_SHADER_READY, shaders, 0, 50);
		wr32(MALI_BASE + GPU_TILER_PWROFF, tiler);
		mali_wait(MALI_BASE + GPU_TILER_READY, tiler, 0, 50);
		wr32(MALI_BASE + GPU_L2_PWROFF, l2);
		mali_wait(MALI_BASE + GPU_L2_READY, l2, 0, 50);
	}
	wr32(MFGCFG_BASE + MFG_CG_SET, MFG_CG_BG3D);
	__asm__ volatile("dsb sy");

power_off:
	/* Everything that came up goes down again, the cores first and the bridge last. */
	while (up-- > 0) {
		const struct mali_domain *d = &mali_domains[up];

		if (up == 1 && !mali_bus_close()) {
			out("  the bus protection did not close; leaving MFG up\n");
			break;
		}
		out("  powering ");
		out(d->name);
		out(mali_domain_off(d) ? " off\n" : " off: NO ANSWER\n");
	}
	wr32(TOPCKGEN_BASE + CLK_CFG_1_CLR, MFG_SEL_FIELD | MFG_SEL_PDN);
	wr32(TOPCKGEN_BASE + CLK_CFG_1_SET, clk_cfg1 & (MFG_SEL_FIELD | MFG_SEL_PDN));
	__asm__ volatile("dsb sy");

rails_off:
	if (we_lit_vgpu) {
		pwrap_write(MT6358_BUCK_VGPU_CON0, vgpu_con & ~1u);
	}
	if (we_lit_vsram) {
		pwrap_write(MT6358_LDO_VSRAM_GPU_CON0, vsram_con & ~1u);
	}
	out("GPU probe done\n");
#endif /* !BOARD_MT6785 */
}
#endif /* GPU_PROBE */

#if LOADER_STAGEBANDS
/*
 * Written straight to the LK framebuffer's physical address: no MMU, no display_find(), no
 * fbcon. Stage 0 is the first store this program makes, so a coloured band on the panel is
 * proof that LK entered it at all -- the one thing pstore and the menu could not tell apart.
 */
static void band_raw(uint32_t stage, uint32_t color)
{
	volatile uint32_t *fb = (volatile uint32_t *)BOARD_LK_FB_BASE;
	uint32_t pitch_words = BOARD_LK_FB_PITCH / 4;
	uint32_t rows = BOARD_PANEL_H / 8;
	uint32_t y0 = stage * rows;

	for (uint32_t y = 0; y < rows; y++) {
		for (uint32_t x = 0; x < BOARD_PANEL_W; x++) {
			fb[(y0 + y) * pitch_words + x] = color;
		}
	}
}

/* Volatile so the compiler cannot delete the rest of the loader: this build stops after the
 * bands, but its size and layout stay those of the normal loader that is known to run. */
static volatile int stagebands_halt = 1;
#endif

#if WDT_STAGES
static volatile int wdt_stage_park = 1;

static inline void wdt_stage_arm(uint32_t length)
{
	wr32(TOPRGU_LENGTH, length);
	wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
	wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);
}
#endif

#if BISECT_AT
static volatile int bisect_halt = 1;

/* Exit through a warm watchdog reset, so DRAM (and the zone) survives the test. */
static void bisect_park(void)
{
	wr32(TOPRGU_LENGTH, 0xc008u);
	wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
	wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);
	while (bisect_halt) {
		__asm__ volatile("wfe");
	}
}
#endif

void mtkloader_main(uint64_t dtb)
{
#if PRE_P0_ARM
	/* Test: the same TOPRGU writes the staged build makes just before P0. */
	wr32(TOPRGU_LENGTH, 0xa008u);
	wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
	wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);
#endif
#if WDT_STAGES && !START_WDT_ONLY
	wdt_stage_arm(0xa008u);
#endif
#if TRACE_TAGS
	trace_tag("P0 entered");
#endif
#if PARK_AFTER_P0
	{
		/* Volatile, so the compiler keeps the whole normal path behind it (full-size build). */
		static volatile int park_after_p0 = 1;

		if (park_after_p0) {
			for (;;) {
				__asm__ volatile("wfe");
			}
		}
	}
#endif
#if WDT_STAGES && !START_WDT_ONLY
	wdt_stage_arm(0xc008u);
	if (wdt_stage_park) {
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif
#if P0_TEST
	{
		uint64_t el, ticks = dbg_ticks();

		__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
		dbg_puts("[TAG] P0 entered ticks ");
		dbg_hex(ticks, 16);
		dbg_puts(" EL ");
		dbg_dec(el >> 2);
		dbg_puts("\n");
		plog_flush();
		/* A 10 s watchdog: a fast, unmistakable reboot loop if this code runs. */
		wr32(TOPRGU_LENGTH, ((10u * 32768u / 512u) << 5) | 0x8u);
		wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
		wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif
#if ZONE_WRITE_TEST
	{
		static volatile uint32_t bss_word;
		volatile uint32_t *zone = (volatile uint32_t *)0x4d05f000ULL;
		uint64_t el, sctlr;

		__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
		el >>= 2;
		if (el == 2) {
			__asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
		} else {
			__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
		}
		if (sctlr & 1) {
			for (;;) {
				__asm__ volatile("wfe");    /* MMU on: blink */
			}
		}
		bss_word = 0x12345678u;
		if (bss_word != 0x12345678u) {
			for (;;) {
				__asm__ volatile("wfe");    /* BSS write did not take: blink */
			}
		}
		zone[0] = 0x12345678u;
		if (zone[0] != 0x12345678u) {
			for (;;) {
				__asm__ volatile("wfe");    /* zone not writable: blink */
			}
		}
		wdt_disable();                          /* both writable: silence */
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif
#if MMU_STATE_TEST
	{
		uint64_t el, sctlr;

		__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
		el >>= 2;
		if (el == 2) {
			__asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
		} else {
			__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
		}
		if (sctlr & 1) {
			/* MMU on: leave LK's watchdog alone, so the board resets in ~36 s. */
			for (;;) {
				__asm__ volatile("wfe");
			}
		}
		wdt_disable();  /* MMU off: quiet, no loop. */
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif
#if OVL_DUMP
	plog_reset();
	dbg_puts("D0 entered\n");
	plog_flush();
	dbg_puts("D1 SRC_CON ");
	dbg_hex(rd32(OVL0_BASE + OVL_SRC_CON), 8);
	dbg_puts("\n");
	plog_flush();
	dbg_puts("D2 L0_CON ");
	dbg_hex(rd32(OVL0_BASE + OVL_L0_CON), 8);
	dbg_puts(" ADDR ");
	dbg_hex(rd32(OVL0_BASE + OVL_L0_ADDR), 8);
	dbg_puts(" PITCH ");
	dbg_hex(rd32(OVL0_BASE + OVL_L0_PITCH), 8);
	dbg_puts("\n");
	plog_flush();
	dbg_puts("D3 L1_CON ");
	dbg_hex(rd32(OVL0_BASE + OVL_L1_CON), 8);
	dbg_puts(" ADDR ");
	dbg_hex(rd32(OVL0_BASE + OVL_L1_ADDR), 8);
	dbg_puts("\n");
	plog_flush();
	lk_dtb = dtb;
	chain_android();
#endif
#if LOADER_PAINT
	{
		uint64_t paint_base = PAINT_BASE ? PAINT_BASE : LK_FB_BASE;
		volatile uint32_t *fb = (volatile uint32_t *)paint_base;
		uint32_t words = LK_FB_PITCH / 4;

		for (uint32_t y = 0; y < PANEL_H; y++) {
			for (uint32_t x = 0; x < PANEL_W; x++) {
				fb[(uint64_t)y * words + x] = 0xff00ff00u;
			}
		}
		plog_reset();
		dbg_puts("== paint: full screen green at ");
		dbg_hex(paint_base, 16);
		dbg_puts(" ==\n");
		plog_flush();
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif
#if LOADER_TRACE
	plog_reset();
	dbg_puts("T0 entered\n");
	plog_flush();
	dbg_puts("T1 marker ");
	dbg_hex(marker_get(), 8);
	dbg_puts("\n");
	plog_flush();
	wdt_disable();
	dbg_puts("T2 wdt returned\n");
	plog_flush();
	lk_dtb = dtb;
	display_find();
	dbg_puts("T3 display returned, base ");
	dbg_hex(fb_base, 16);
	dbg_puts(" pitch ");
	dbg_hex(fb_pitch, 8);
	dbg_puts("\n");
	plog_flush();
	fbcon_init(fb_base, fb_pitch, 0, 1);
	dbg_puts("T4 fbcon returned\n");
	plog_flush();
	for (;;) {
		__asm__ volatile("wfe");
	}
#endif
#if RESCUE_LOG_FIRST
	wdt_disable();
	rescue_log();
	chain_android();
#endif
#if MARKER_ZERO
	marker_set(0);
	plog_flush();
	for (;;) {
		__asm__ volatile("wfe");
	}
#endif
#if MARKER_ZERO_ONCE
	marker_set(0);
	plog_flush();
#endif
#if MARKER_CLEAR_FIRST
	if (marker_get() == MARK_DONE) {
		marker_set(0);
		plog_flush();
	}
#endif
#if LOADER_FLUSHTAG
	plog_reset();
	dbg_puts("== flushtag: entered, marker ");
	dbg_hex(marker_get(), 8);
	dbg_puts(" ticks ");
	dbg_hex(dbg_ticks(), 16);
	dbg_puts(" ==\n");
	plog_flush();
	wdt_disable();
	for (;;) {
		__asm__ volatile("wfe");
	}
#endif
#if LOADER_STAGEBANDS
	band_raw(0, 0xffff0000u);       /* red: mtkloader_main was entered */
	plog_reset();
	dbg_puts("== stage bands: entered mtkloader_main ==\n");
#endif
#if LOADER_ENTRYTAG
	plog_reset();
	dbg_puts("== entrytag: mtkloader_main entered ==\n");
#endif
	uint32_t mark = marker_get();
	enum loader_marker_action action = loader_marker_action(mark, XNU_IMAGE_EPOCH, XNU_RETURN_VIA_WATCHER);
#if TRACE_TAGS
	entry_marker = mark;
	trace_marker();
	plog_flush();
#endif
#if LOADER_ENTRYTAG
	dbg_puts("== entrytag: marker_get returned ==\n");
#endif
#if LOADER_STAGEBANDS
	band_raw(1, 0xff00ff00u);       /* green: the bprz word was read without hanging */
	dbg_puts("stage bands: marker_get() returned\n");
#endif
	wdt_disable();
#if TRACE_TAGS
	trace_tag("PW after wdt_disable");
#endif
#if BISECT_AT == 1
	bisect_park();
#endif
#if LOADER_ENTRYTAG
	dbg_puts("== entrytag: wdt_disable returned ==\n");
#endif
#if LOADER_STAGEBANDS
	band_raw(2, 0xff0000ffu);       /* blue: TOPRGU writes returned */
	dbg_puts("stage bands: wdt_disable() returned\n");
#endif
	lk_dtb = dtb;
	if ((XNU_IMAGE_EPOCH || XNU_RETURN_VIA_WATCHER) && action == LOADER_CHAIN) {
		/* Do not touch OVL or stale XNU page tables just to hand LK's Android image back. */
#if TRACE_TAGS
		trace_tag("PC chain after reset");
#endif
		chain_android();
	}

#if MARKER_CLEAR
	/*
	 * One-off recovery: a previous run left MARK_RUNNING behind, and rescue_log() now dies on
	 * the stale page tables / message buffer it reads. Consume the marker and go back to
	 * Android; the next boot of a normal image starts clean.
	 */
	dbg_puts("== mtkloader: clearing the marker ==\n");
	marker_set(0);
	chain_android();
#endif

#if LOADER_STAGEBANDS
	display_find();
	band_raw(3, 0xffffff00u);       /* yellow: OVL0 was read, fb_base/pitch found */
	fbcon_init(fb_base, fb_pitch, 0, 1);
	band_raw(4, 0xffff00ffu);       /* magenta: text console ready */
	dbg_puts("stage bands: display_find() and fbcon_init() returned\n");
	if (stagebands_halt) {
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif

#if LOADER_SELFTEST
	/*
	 * One flash answers three questions with the panel and with Android's pstore: does LK
	 * start this program from the slot it booted; does DRAM keep the marker across a manual
	 * reset; and is /sys/fs/pstore/console-ramoops a live view of the zone? It writes a crumb,
	 * paints a colour only this build uses (green: first entry, blue: the marker was there),
	 * and never starts XNU. Built with -DLOADER_SELFTEST=1; the normal build has none of it,
	 * so the one below is the first write and proves the program ran at all.
	 */
	plog_reset();
	dbg_puts("== mtkloader selftest: entered ==\n");
#endif

#if !SKIP_DISPLAY
	display_find();
	fbcon_init(fb_base, fb_pitch, 0, 1);
#else
	/* No MMIO, but XNU still gets LK's framebuffer: its own display driver brings the panel up. */
	fb_base = LK_FB_BASE;
	fb_pitch = LK_FB_PITCH;
#endif

#if LOADER_ENTRYTAG
	dbg_puts("== entrytag: display ready ==\n");
#endif
#if TRACE_TAGS
	trace_tag("PD display prepared");
#endif

#if LOADER_SELFTEST
	{
		uint32_t prev = mark;

		dbg_puts("marker pa ");
		dbg_hex(MARKER_PA, 10);
		dbg_puts(" at entry ");
		dbg_hex(prev, 8);
		dbg_puts(prev == MARK_RUNNING ? " (kept across the reset)\n" : " (not set)\n");
		marker_set(MARK_RUNNING);
		fb_rect(0, 0, PANEL_W, PANEL_H,
		        prev == MARK_RUNNING ? 0xff0000ffu : 0xff00ff00u);
		out(prev == MARK_RUNNING ? "selftest: the marker survived (blue)\n"
		    : "selftest: first entry, marker written (green)\n");
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
#endif

#if RESCUE_LOG_NOW
	/*
	 * One-off: the XNU of the previous run is dead in DRAM (its own timer never fired,
	 * so nothing was saved). Read its static loader_log through the symbols of the same
	 * payload, put it into ramoops, then go back to Android.
	 */
	out("== mtkloader: forced rescue of the XNU log left in DRAM ==\n");
	rescue_log();
	dbg_delay_ms(5000);
	chain_android();
#endif

	if (action == LOADER_CHAIN) {
		/* XNU's log was saved when it came back; leave ramoops as it is. Consume the word:
		 * otherwise every later boot -- a new test image, say -- would chain Android again
		 * instead of running. */
		chain_android();
	}
	if (action == LOADER_RESCUE) {
		/* XNU never came back. rescue_log() reads its static log through the same payload's
		 * symbols; clear the marker only after that returns, so a crash in the rescue leaves
		 * it set and the next boot tries again. */
#if TRACE_TAGS
		trace_tag("PR before rescue_log");
#endif
		rescue_log();
		marker_set(0);
		dbg_delay_ms(5000);
		chain_android();
	}

#if BISECT_AT == 2
	trace_tag("PR before plog_reset");
	bisect_park();
#endif
	plog_reset();
	plog_flush();           /* the zone is this run's from here, even without TRACE_TAGS' first tag */
	/*
	 * Every finished line goes to DRAM from here on. A hang before watcher_start() (payload
	 * parse, the system image, the firmware blobs, the device tree) would otherwise leave the
	 * ring only in the cache: a manual reset loses it and the zone still reads as the last
	 * run's. The watcher is not up yet at those steps, so this is the only copy that survives.
	 */
	plog_eager = 1;
#if TRACE_TAGS
	trace_marker();
	trace_tag("P1 after plog_reset");
#endif
#if BISECT_AT == 3
	bisect_park();
#endif
#if TOUCH_PROBE && BOARD_TOUCH_TCM
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	out("== mtkloader: touch screen probe ==\n");
	touch_probe();
	dbg_delay_ms(4000);
	chain_android();
#endif
#if GPU_PROBE
	if (pmsg_take(gpu_probe_flag, sizeof(gpu_probe_flag) - 1)) {
		fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
		fbc.x = 0;
		fbc.y = fbc.top = 0;
		plog_eager = 1;         /* a hung probe must still leave its last line in ramoops */
		out("== mtkloader: GPU probe ==\n");
		gpu_probe();
		plog_eager = 0;
		plog_flush();
		dbg_delay_ms(4000);
	}
	chain_android();
#endif
#if MSDC_TEST
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	out("== mtkloader: eMMC read test ==\n");
	msdc_self_test();
	dbg_delay_ms(4000);
	wdt_disable();
	chain_android();
#endif
	if (!boot_choice()) {
		chain_android();
	}
#if TRACE_TAGS
	trace_tag("P2 after boot_choice");
#endif
#if BISECT_AT == 5
	bisect_park();
#endif
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	fbc.fg = 0xff40ff40u;
	out("== mtkloader: Darwin/XNU on " BOARD_NAME " ==\n");
	fbc.fg = 0xffffffffu;
	out("LK dtb ");
	out_hex(dtb);
	out("\n");
	connsys_dt_report(dtb);         /* Wi-Fi step 1: what Android's tree says of CONNSYS (mtkconnsys.h) */
#if CONNSYS_EMI_SETUP || CONNSYS_POWER_ON || CONNSYS_AP_DUMP || CONNSYS_AP_CYCLE
	keep_begin();                   /* the watcher's snapshot must still show this report */
#endif
#if CONNSYS_EMI_SETUP
	connsys_emi_setup();            /* the firmware's EMI window and remap; then XNU, as usual */
#endif
#if CONNSYS_POWER_ON
	plog_eager = 1;                 /* a hung power-on must still leave its last line in ramoops */
	connsys_power_on_report();      /* vendor-order power-on, chip IDs, vendor off, restore (mtkconnsys.h) */
	plog_eager = 0;
#endif
#if CONNSYS_AP_DUMP || CONNSYS_AP_CYCLE || CONNSYS_POWER_ON
#if CONNSYS_AP_DUMP
	connsys_ap_report();            /* the AP-side switch and bus protection, read-only (mtkconnsys.h) */
#endif
#if CONNSYS_AP_CYCLE
	connsys_ap_cycle_report();      /* the kernel's guarded round trip, run from here */
#if CONNSYS_AP_DUMP
	connsys_ap_report();            /* what it left behind */
#endif
#endif
#if CONNSYS_EMI_SETUP || CONNSYS_POWER_ON || CONNSYS_AP_DUMP || CONNSYS_AP_CYCLE
	keep_end();
#endif
#if CONNSYS_PARK
	out("\n== parked: photograph this; reset with Power + Volume Down ==\n");
	plog_flush();
	for (;;) {
		__asm__ volatile("wfe");
	}
#else
	out("\n== CONNSYS done; on to XNU, the watcher saves this report ==\n");
	plog_flush();
#endif
#endif
	run_xnu();
}
