/*
 * Board constants for the Xiaomi Redmi Note 10S (`rosemary`), MediaTek MT6785V/CD (Helio G95).
 * build.sh includes this file when it is given DEVICE=rosemary; everything it does not set
 * stays the X6826B's, so every value below is deliberate.
 *
 * Sources: arch/arm64/boot/dts/mediatek/{mt6785.dts,rosemary.dts,touchscreen.dtsi} from
 * android_kernel_xiaomi_mt6785 (lineage-24.0) and BoardConfig.mk from
 * Device_xiaomi_rosemary_1 (lineage-24.0). AGENTS.md §7 has the table with sources.
 */

#define BOARD_NAME              "rosemary (MT6785)"
#define BOARD_DARWIN_BOARD      "rosemary"
#define BOARD_MT6785            1

/*
 * LK's framebuffer. The running device tree's `chosen/atag,videolfb` struct (what LK's ATAG
 * carries and what Android's disp driver uses) says 0x7bd20000:
 *   [DISP][DT][videolfb] fb_base = 0x7bd20000
 *   disp_hal_allocate_framebuffer: pa_start=0x7bd20000, pa_end=0x7dffffff
 * The DTBO property `atag,videolfb-fb_base_l` (0x7e605000) is a different, stale value and is
 * NOT the scanned buffer. Verified on the unit: a full-screen paint at 0x7bd20000 turns the
 * panel green, while the same paint at 0x7e605000 leaves LK's logo untouched.
 * The panel is 1080x2400; LK aligns the width to 32 pixels, so 1088 pixels a row = 4352 bytes.
 * display_find() still reads LK's OVL0 layer and takes the pitch from there; this is only the
 * fallback when LK's layer says something else.
 */
#define BOARD_LK_FB_BASE        0x7bd20000ULL
#define BOARD_LK_FB_SIZE        0x017e8000ULL
#define BOARD_LK_FB_PITCH       4352u
#define BOARD_PANEL_W           1080u
#define BOARD_PANEL_H           2400u

/* OVL0: mt6785.dts disp_ovl0@14008000 (NOT the MT6768's 0x1400b000, which is RDMA0 here). */
#define BOARD_OVL0_BASE         0x14008000ULL
/*
 * MM_MUTEX is at 0x14016000 on the MT6785 (mt6785.dts), not the MT6768's 0x14001020 that the
 * X6826B loader writes; LK leaves the mutex running, so the loader does not touch it.
 */
#define BOARD_DISPLAY_MUTEX     0
/*
 * LK's extra overlay layer has not been seen on this board. Writing SRC_CON = 1 would switch
 * off layer 1, which is where LK sometimes leaves the framebuffer on MT6785 (the begonia port
 * reads both), so leave the compositor as LK set it.
 */
#define BOARD_DISPLAY_DROP_EXTRA_LAYERS 0

/* Goodix GT9885 / FocalTech on I2C0, not the X6826B's SPI TCM controller: no touchfw.h, no
 * TCM code. The touch driver for these comes later (AGENTS.md stage 8). */
#define BOARD_TOUCH_TCM         0
/* MT6785's big cores are Cortex-A76 on their own OPP table; the MT6768 table is not its. */
#define BOARD_BIG_CORES_CLOCK   0
/*
 * The big cluster while it is still off: 2002 MHz at 1.100 V, cpufreq_v1's mt6785 L table
 * (cpu6/7, VPROC1, ARMPLL_L_CON1 0x214). The little cluster and CCI are left as LK set them.
 * 0 leaves the big cluster alone.
 */
#define BOARD_BIG_CPU_MHZ       2002
#define BOARD_BIG_CPU_UV        1100000

/*
 * Root file system, two switches that must not both be on (mtkloader.c).
 *
 *   XNU_ROOT_EMMC   the MT6768's path (emmc_root=1, hakios.mtk_emmc.c). rosemary has no eMMC and
 *                   that driver is not built for MT6785, so this stays 0: with it on, XNU panics in
 *                   IOFindBSDRoot with "the eMMC's xnusys partition could not be read".
 *   XNU_ROOT_UFS    this SoC's path (ufs_root=1, hakios.mtk6785_ufs.c): the root is container 0
 *                   of "xnusys". The unit has that partition since 2026-12-06: 11.00 GiB carved
 *                   off the end of userdata (tools/userdata-carve.py: userdata 37.72 GiB, xnusys
 *                   lba 12731904..15615991, both GPT copies CRC-checked). It now holds three
 *                   APFS containers back to back:
 *                     c=0  Apple's Darwin root volume, userland/flash/rootfs.apfs (extracted from
 *                          the IPSW; 5,628,755,968 B = 1,374,208 x 4096, sha256 9f430a58…)
 *                     c=1  the OS cryptex, userland/flash/cryptex-os.dmg (2,726,297,600 B)
 *                     c=2  the App cryptex, sysimage/cryptex-app.dmg (10,485,760 B)
 *
 *                   But for the flash boot this stays 0: the root is then the *boot volume* of the
 *                   payload's flashboot.apfs (md0), and the boot arg root_apfs=ufs0 makes init
 *                   (userland/src/init.c, flash_root) mount container 0 on /flash, switch the root
 *                   to it, and mount containers 1 and 2 as Cryptexes/OS and Cryptexes/App -- the
 *                   dyld shared cache lives in the first. XNU_ROOT_UFS 1 roots on container 0
 *                   directly and skips stage0/init, which leaves no cryptexes to mount (run 7).
 *
 * Both 0 is a real state: RAM-disk root. With the payload's "system" entry present it is md0
 * (the boot volume here); without one the payload's ramdisk is md0, which is the first user
 * space this port ran.
 */
#define XNU_ROOT_EMMC           0
#define XNU_ROOT_UFS            0

/* apuart0: mt6785.dts serial@11002000 */
#define BOARD_UART_BASE         0x11002000ULL

/*
 * ramoops/pstore: measured on the phone, 2026-12-06, and checked against the source of the
 * kernel the phone actually runs -- 4.14.332-perf, not the 4.19 tree used for the DTS.
 *
 * Runtime cmdline:
 *   ramoops.mem_address=0x4d010000 ramoops.mem_size=0xe0000
 *   ramoops.console_size=0x40000 ramoops.pmsg_size=0x10000
 * /proc/iomem shows that split into:
 *   0x4d010000-0x4d05efff  79 x 4K   dump records (dmesg-ramoops-0 .. -78)
 *   0x4d05f000-0x4d09efff  0x40000  console   ("console-ramoops")
 *   0x4d09f000-0x4d0defff  0x40000  bconsole  ("console-ramoops-2")
 *   0x4d0df000-0x4d0dffff  8 x 0x200 ftrace
 *   0x4d0e0000-0x4d0effff  0x10000  pmsg      ("pmsg-ramoops-0")
 *
 * That is the 4.14 MediaTek layout: fs/pstore/ram.c (lineage-23.0, 4.14.356; same in
 * lineage-20, 4.14.326) subtracts console_size * 2 and registers "console" then "bconsole".
 * The 4.19 tree has only one
 * console zone and always names it console-ramoops-0; do not use that name here. In 4.14
 * fs/pstore/inode.c, the first console zone (cprz, id 0) is "console-ramoops" and the AEE
 * bconsole (bprz, id 2) is "console-ramoops-2". The loader therefore uses cprz.
 *
 * persistent_ram header is 3 x u32: sig "DBGC", start, size -- the same struct the loader's
 * ramoops_hdr writes (4.14 fs/pstore/ram_core.c).
 */
/* 1080x2400 at scale 3 is 360x800 points, the iPhone layout the rest of this port is tuned for. */
#define BOARD_DISPLAY_SCALE         3
#define BOARD_RAMOOPS_CONSOLE       0x4d05f000ULL
#define BOARD_RAMOOPS_CONSOLE_SIZE  0x40000u
#define BOARD_RAMOOPS_PMSG          0x4d0e0000ULL
#define BOARD_RAMOOPS_PMSG_SIZE     0x10000u

/*
 * Run-state marker across a warm reset, measured on the phone (2026-12-07).
 *
 * Why it is where it is: the marker has to survive a reset without touching anything Android
 * or XNU uses. The `mediatek,pstore` reserved region (cmdline ramoops.mem_address=0x4d010000
 * mem_size=0xe0000, /proc/iomem shows its `persistent_ram` blocks) is the one range already
 * proven to keep its bytes across reboots -- console-ramoops was byte-identical before and
 * after an `adb reboot`. Its bprz/bconsole zone, 0x4d09f000 + 0x40000 (4.14 fs/pstore/ram.c
 * registers it as the second console; fs/pstore/inode.c names it console-ramoops-2), has never
 * produced a file on this phone -- /sys/fs/pstore holds only console-ramoops, because the zone
 * is empty -- so it is the free part. The three copies (marker_set writes +0, +64, +128) sit
 * at +0x100 and leave the 12-byte persistent_ram header at 0x4d09f000 alone.
 *
 * 0 = no marker; the loader then boots XNU on every start and chains Android directly when XNU
 * returns, instead of deciding by a word in DRAM. With it set, a boot that finds MARK_RUNNING
 * knows the previous XNU never came back and reads its static log out of DRAM (rescue_log)
 * before the kernel load, and before Android can overwrite that memory.
 */
#define BOARD_MARKER_PA         0x4d09f100ULL

/*
 * XNU's memory window: measured on the phone (2026-12-06), not guessed.
 *
 * The LK-fixed memory node in the running device's DT
 * (/sys/firmware/devicetree/base/memory/reg) is 0x40000000 + 0x100000000, i.e. 4 GiB, and
 * /proc/iomem shows the usable System RAM c0000000-ffcfffff (0x3fd00000 bytes). The window
 * is exactly that range: it ends at the reserved 1 MiB hole at 0xffd00000, so it touches
 * neither the framebuffer (0x7e605000), the mblocks below it, nor the RAM above the hole.
 * AGENTS.md §7.9 records the commands and the raw values.
 */
#define BOARD_XNU_PHYS_BASE     0xc0000000ULL
/*
 * The window ends at 0xff000000, not 0xffd00000: 0xff000000..0xff3fffff is the CONNSYS
 * firmware's EMI window and mtk_emi=1 in XNU takes it (zero, remap, MPU region 27). The
 * 9 MiB between the window and the reserved hole goes with it because the map is one
 * range; XNU loses 13 MiB of its ~1 GiB. Proven with this size: loader run #5 booted
 * XNU (CONNSYS_EMI_SETUP) with the same shrink, 2026-12-12.
 */
#define BOARD_XNU_MEM_SIZE      0x3f000000ULL

/* "pram": unmeasured too; no node, no zeroing of unclaimed DRAM. */
#define BOARD_PANIC_LOG_BASE    0ULL
#define BOARD_PANIC_LOG_SIZE    0u
