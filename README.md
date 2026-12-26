# HakiOS for Xiaomi Redmi Note 10S (`rosemary`, MediaTek MT6785)

Port of the Darwin/XNU 22.5.0 kernel (`xnu-8796.121.2`) and iOS 16.5 userland to the **Xiaomi Redmi Note 10S** (`rosemary`, MediaTek Helio G95 / MT6785), built on top of the [HakiOS](https://github.com/oosexgang) project.

This document only summarizes status that has been **proven on a physical phone**. Logs, measurement numbers, boot-arg lists, and experiment history are in [`AGENTS.md`](AGENTS.md); MT6785 Wi-Fi details are in [`docs/wifi-mt6785.md`](docs/wifi-mt6785.md).

> **Status summary (2026-12-18):** XNU boots to SpringBoard on the native 1080×2400 panel; UI rendering goes through CoreAnimation → GLES/Mesa Panfrost on the Mali-G76 (not Metal); root APFS and both cryptexes are read from the `xnusys` partition via a *read-only* UFS driver; FocalTech FT5452 touch, volume buttons, power button, battery percentage, and charger status work; Wi-Fi/CONNSYS is proven up to stage E1 (STP full mode), while stage E2 only reaches sending `WIFI_START` — no ack yet, radio not active. Audio, modem, Bluetooth, camera, and sensors have no driver yet.

---

## Status proven on the phone

| Component | Status and evidence |
| :--- | :--- |
| **Boot & kernel** | XNU 22.5.0 boots on the phone via `mtkloader`; GICv3, timer, and Darwin userland run up to SpringBoard/`launchd.darwin`. |
| **Display** | OVL0 at `0x14008000`, LK framebuffer measured at `0x7bd20000`, native panel **1080×2400** (`MiniIOMobileFramebuffer`). `fb_flip=1` uses two image buffers in DRAM and removes tearing. |
| **CPU** | Big Cortex-A76 cluster can run at **2002 MHz @ 1.100 V**; little cluster reads 1174 MHz. XNU uses `cpus=4` during bring-up. |
| **Storage (UFS)** | **Read-only** UFSHCI driver at `0x11270000` finds `xnusys` on LUN 2. APFS "System", OS cryptex, and App cryptex volumes are read from flash; userland runs as root on UFS. Writes are refused (`EROFS`/`B_WRITE`), no partition write support. |
| **GPU / render** | Mali-G76 MC4 at `0x13040000` reaches **step 6/6**; identity `WRITE_VALUE` job and via-GPU-page-table job pass. Clocks of 218 MHz (`mainpll_d5`), 420 MHz, and 900 MHz (`MFGPLL`, VGPU 875 mV) are proven on the phone. CoreAnimation runs through **GLES/Mesa Panfrost zero-copy**, not the Metal driver. |
| **Touchscreen** | FocalTech **FT5452** at I2C0 `0x38`, reset GPIO2, IRQ GPIO1, reads reports via AP-DMA. With 1 ms GPIO polling: **10/10 short swipes registered**, Settings taps work directly, 0 I²C errors. Coordinates are normalized to the full 1080×2400 panel. |
| **Buttons** | Volume up/down via keypad `0x10010000` (after `KP_EN=1` and debounce 1024), power via MT6359 `TOPSTATUS`. Volume HUD does not appear yet because the minimal userland does not provide it. |
| **Battery & charger** | MT6359 BATON detects battery presence; battery percentage (e.g. 99%) is read via `RTC_AL_MTH` and displayed by `HakiosBattery` (IOPMPowerSource). MT6360 charger status (`CHG_EN`, `CHG_STAT`, `PWR_RDY`) is read **read-only**; no fuel gauge/charging control yet. |

### Wi-Fi / CONNSYS MT6631

| Stage | Status |
| :--- | :--- |
| **A — EMI + MPU** | **Proven.** 4 MiB EMI window at `0xff000000` taken by XNU, `INFRACFG_AO` remap programmed, MPU region 27 SET via SMC (`smc=0` twice). |
| **B — Power on/off** | **Proven.** Vendor sequence powers CONNSYS on (`IP_VER 0x10020600` matches), then full power-off and restore. |
| **C — ROM patch** | **Proven.** MCU/BT/Wi-Fi ROM patch (the phone's own blob) copied to the EMI window; MCU reaches idle `0x1d1e`. |
| **D — WMT MAND** | **Proven.** BTIF polling + WAK, PDA MCU patch, `WMT_RESET`, `SET_CHIP_ID` (0x6785), and `QUERY_A_DIE` succeed. |
| **E1 — STP full mode** | **Proven.** `QUERY_STP` MAND → `SET_STP` option `0x01680EDB` → `QUERY_STP` full mode replies `0x01680edb`. |
| **E2 — WLAN firmware** | **Partial.** v8/v9 downloads firmware via HIF/PDMA (HVR/FVR `0x8a00`, 3 `DOWNLOAD_CONFIG` acks, two EMI sections mismatch 0, TX HW ring 3 picks up 14 packets) and sends `WIFI_START` seq `0xe`. However there is **no `CMD_RESULT` for start**, `SW_SYNC0` stays `0x4` (only `N9_DONE`), the radio is not active, and there is no association/Apple80211 yet. Power-off + restore remains clean. |

---

## Partial, unfinished, or not yet present

- **Full Wi-Fi:** no WLAN driver, association, or Darwin networking yet; the cause of the missing `WIFI_START` ack is still open.
- **Bluetooth, modem/cellular (CCCI), audio (AFE + AW87xxx), camera, torch, haptic, sensors, thermal, USB:** no driver yet.
- **GPU:** not Metal. Opening/closing apps and scrolling still incur CoreAnimation draw/shader/texture cost on the CPU; a four-app test once stopped drawing for ~38 seconds while the system stayed alive — cause not yet resolved.
- **Touch:** remaining scroll/transition delay is in the render path, not the I²C driver (post→event median ~0.7 ms, p90 ~2.7 ms).
- **Return/guard:** the timeout watcher once returned the phone to Android slot A, but the *guarded return* mechanism has not been fully tested.

---

## Test phone status and warnings

Test device: `D6K7PZ9HNNT8TCBU`. As of 2026-12-18 Android slot A is healthy (`_a`, `sys.boot_completed=1`, KernelSU active), but `boot_a` **still contains the XNU v9 image** that chain-boots to Android; restoring stock from `backup/2026-12-06-current/boot_a.img` (sha256 `1ea6e71e…f60bb2ee`) is still pending and must be done via fastboot, reached with the physical **Power + Volume Down** buttons. The first 32 bytes of `misc` BCB remain zero.

- **Do not** use `adb reboot bootloader` (writes BCB `bootonce-bootloader`).
- **Do not** rely on `fastboot boot` on this unit — LK drops USB while `Booting`; test images are written to the boot slot with a backup and recovery procedure.
- Do not write `userdata`, `super`, `preloader`, `lk`, `nvram`, `persist`, or other partitions; the MT6785 UFS driver is intentionally read-only.
- Do not commit proprietary blobs (touch, CONNSYS/WLAN, audio firmware) to the repo; test firmware is taken from the phone's own `/vendor/firmware`.

---

## Build and validation

```sh
# Validate device/SoC/config structure
tools/hakios-device.py check rosemary

# Prepare .config and list built drivers
make rosemary_defconfig
make config

# Build kernel (needs xnu-src + toolchain; see docs/getting-started/building.md)
make kernel

# Build rosemary loader
make loader DEVICE=rosemary
```

The test payload used on the phone must include `system`:

```sh
python3 xnuloader/mkpayload.py -o build-payload.bin \
  kernel=hakios-kernel \
  system=userland/flashboot.apfs \
  ramdisk=userland/root.apfs
```

Build artifacts (`hakios-kernel`, `output/`, `logs/`, `backup/`, payload, boot images) are local and not tracked by git. Boot-arg details and build order are in [`AGENTS.md`](AGENTS.md).

---

## Repo structure

```text
devices/rosemary/        # device layer: config, loader.h, device status
mtk/mt6785/drivers/      # MT6785 drivers: input, storage, gpu, wifi, power
mtk/mt6785/configs/      # MT6785 SoC config fragments
mtk/loader/              # mtkloader: XNU chainloader
mtk/tools/               # chainboot, unpack/repack, image tooling
xnu/                     # XNU kernel patches/headers/additions (MiniIOMobileFramebuffer, etc.)
userland/                # minimal Darwin userland, display/input/touch hooks
xnuloader/               # Mach-O XNU payload packer
docs/                    # docs/wifi-mt6785.md, boot-args, and other technical docs
```

This repo still includes the MT6768/MT6833 layers from upstream as structural reference; the active target — and the only one whose status is recorded here — is **rosemary (MT6785)**.

---
**by:Java_nih_deks**
## License

XNU kernel components are subject to the **Apple Public Source License (APSL 2.0)**. MediaTek platform drivers, the loader shim, and device layers are licensed under the **MIT License**
