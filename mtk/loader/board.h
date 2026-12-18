/*
 * The board mtkloader is built for.
 *
 *   DEVICE=rosemary mtk/loader/build.sh     (or make loader DEVICE=rosemary)
 *
 * passes -DDEVICE=rosemary and -I devices/rosemary, so this file includes the device's own
 * loader.h and takes its board constants from there. With no DEVICE the loader is the X6826B's
 * (MT6768), the board it was written and measured on; the defaults below are that board's.
 *
 * Every value a device does not set stays the X6826B's. That is convenient for the X6826B and
 * dangerous for anything else, so a new device header must set, explicitly, every constant it
 * is not sure of. 0 is a value: it means "not known here", and the code that uses it refuses
 * rather than guessing (see RAMOOPS_*, MARKER_PA, PANIC_LOG_SIZE, XNU_MEM_SIZE).
 *
 * Sources for the X6826B values are in its own header history (mtk/loader/mtkdbg.h and
 * mtkloader.c before this file existed); sources for rosemary's are cited next to each value in
 * devices/rosemary/loader.h and in AGENTS.md §7.
 */
#ifndef MTK_LOADER_BOARD_H
#define MTK_LOADER_BOARD_H

/* ---- the device, when one is named ---- */
/*
 * Included first: whatever it defines wins over the X6826B defaults below, and what it leaves
 * out falls back to them.
 */
#if defined(DEVICE)
#define BOARD_HEADER_(name) #name
#define BOARD_HEADER(name) BOARD_HEADER_(name)
#include BOARD_HEADER(loader.h)
#endif

/* ---- the X6826B (MT6768) defaults ---- */

#ifndef BOARD_NAME
#define BOARD_NAME              "X6826B (MT6768)"
#endif
#ifndef BOARD_DARWIN_BOARD
#define BOARD_DARWIN_BOARD      "x6826b"
#endif
/* The SoC the board's loader.h is for: the GPU probe's register sets are per SoC, and so is the
 * choice of header it is built from (mtkmali.h for the MT6768, mtkmali6785.h for the MT6785). */
#ifndef BOARD_MT6785
#define BOARD_MT6785            0
#endif

/* LK's framebuffer (mblock "framebuffer"), the layer LK shows the logo on. */
#ifndef BOARD_LK_FB_BASE
#define BOARD_LK_FB_BASE        0x787b0000ULL
#endif
#ifndef BOARD_LK_FB_SIZE
#define BOARD_LK_FB_SIZE        0x1050000ULL
#endif
#ifndef BOARD_LK_FB_PITCH
#define BOARD_LK_FB_PITCH       2944u       /* 736 pixels: LK aligns the width to 32 */
#endif
#ifndef BOARD_PANEL_W
#define BOARD_PANEL_W           720u
#endif
#ifndef BOARD_PANEL_H
#define BOARD_PANEL_H           1640u
#endif

/* OVL0 and its layer 0 registers (2L variant: layer 1 at CON 0x50, PITCH 0x64, ADDR 0xf60) */
#ifndef BOARD_OVL0_BASE
#define BOARD_OVL0_BASE         0x1400b000ULL
#endif
#ifndef BOARD_DISPLAY_MUTEX
#define BOARD_DISPLAY_MUTEX     1           /* DISP_MUTEX_EN/RUN in MMSYS, as the MT6768 has them */
#endif
#ifndef BOARD_DISPLAY_DROP_EXTRA_LAYERS
#define BOARD_DISPLAY_DROP_EXTRA_LAYERS 1   /* LK's "Orange State" overlay is layer 3 */
#endif

/* The touch controller is a MediaTek TCM one on SPI2 that the loader must carry firmware for
 * (the X6826B's). A device with another touch controller sets this to 0 and the code that needs
 * touchfw.h is not built. */
#ifndef BOARD_TOUCH_TCM
#define BOARD_TOUCH_TCM         1
#endif

/* The MT6768 big-cluster clock table in mtkloader.c; a board whose OPP tables differ sets 0. */
#ifndef BOARD_BIG_CORES_CLOCK
#define BOARD_BIG_CORES_CLOCK   1
#endif
/* A board whose big cluster the loader raises itself (MT6785): MHz and its rail, or 0. */
#ifndef BOARD_BIG_CPU_MHZ
#define BOARD_BIG_CPU_MHZ       0
#endif
#ifndef BOARD_BIG_CPU_UV
#define BOARD_BIG_CPU_UV        0
#endif

/* The AP UART the loader prints to as well as the screen. */
#ifndef BOARD_UART_BASE
#define BOARD_UART_BASE         0x11002000ULL
#endif

/*
 * Android's ramoops zones in DRAM: what the loader writes, Android shows under /sys/fs/pstore.
 * A board that has not measured them sets 0 and the loader writes no pstore at all.
 */
#ifndef BOARD_RAMOOPS_CONSOLE
#define BOARD_RAMOOPS_CONSOLE   0x4d09f000ULL
#endif
#ifndef BOARD_RAMOOPS_CONSOLE_SIZE
#define BOARD_RAMOOPS_CONSOLE_SIZE 0x40000u
#endif
#ifndef BOARD_RAMOOPS_PMSG
#define BOARD_RAMOOPS_PMSG      0x4d0e0000ULL
#endif
#ifndef BOARD_RAMOOPS_PMSG_SIZE
#define BOARD_RAMOOPS_PMSG_SIZE 0x10000u
#endif

/* Run state kept in DRAM across a warm reset (three copies at +0, +64, +128). */
#ifndef BOARD_MARKER_PA
#define BOARD_MARKER_PA         0x80000000ULL
#endif

/* XNU's physical memory window: physBase and memSize from the boot arguments. */
/* iOS's points-to-pixels factor: 3 is an iPhone at 1080x2400 (360x800 points). */
#ifndef BOARD_DISPLAY_SCALE
#define BOARD_DISPLAY_SCALE     2
#endif
#ifndef BOARD_XNU_PHYS_BASE
#define BOARD_XNU_PHYS_BASE     0xc0000000ULL
#endif
#ifndef BOARD_XNU_MEM_SIZE
#define BOARD_XNU_MEM_SIZE      0xfe000000ULL
#endif

/* Panic log ("pram") in DRAM outside XNU's window, kept across a warm reset. */
#ifndef BOARD_PANIC_LOG_BASE
#define BOARD_PANIC_LOG_BASE    0x80100000ULL
#endif
#ifndef BOARD_PANIC_LOG_SIZE
#define BOARD_PANIC_LOG_SIZE    0x80000u
#endif

/* ---- what the rest of the loader calls them ---- */

#define LK_FB_BASE              BOARD_LK_FB_BASE
#define LK_FB_SIZE              BOARD_LK_FB_SIZE
#define LK_FB_PITCH             BOARD_LK_FB_PITCH
#define PANEL_W                 BOARD_PANEL_W
#define PANEL_H                 BOARD_PANEL_H
#define OVL0_BASE               BOARD_OVL0_BASE
#define MT6768_UART_BASE        BOARD_UART_BASE
#define RAMOOPS_CONSOLE         BOARD_RAMOOPS_CONSOLE
#define RAMOOPS_CONSOLE_SIZE    BOARD_RAMOOPS_CONSOLE_SIZE
#define RAMOOPS_PMSG            BOARD_RAMOOPS_PMSG
#define RAMOOPS_PMSG_SIZE       BOARD_RAMOOPS_PMSG_SIZE
#define MARKER_PA               BOARD_MARKER_PA
#define XNU_PHYS_BASE           BOARD_XNU_PHYS_BASE
#define XNU_MEM_SIZE            BOARD_XNU_MEM_SIZE
#define PANIC_LOG_BASE          BOARD_PANIC_LOG_BASE
#define PANIC_LOG_SIZE          BOARD_PANIC_LOG_SIZE

#endif /* MTK_LOADER_BOARD_H */
