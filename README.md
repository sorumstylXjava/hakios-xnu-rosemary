# HakiOS untuk Xiaomi Redmi Note 10S (`rosemary`, MediaTek MT6785)

Port kernel Darwin/XNU 22.5.0 (`xnu-8796.121.2`) dan userland iOS 16.5 ke **Xiaomi Redmi Note 10S** (`rosemary`, MediaTek Helio G95 / MT6785), dibangun di atas fondasi proyek [HakiOS](https://github.com/oosexgang).

Dokumen ini hanya merangkum status yang **sudah terbukti di HP fisik**. Log, angka pengukuran, daftar boot-arg, dan riwayat percobaan ada di [`AGENTS.md`](AGENTS.md); detail Wi-Fi MT6785 ada di [`docs/wifi-mt6785.md`](docs/wifi-mt6785.md).

> **Ringkasan status (2026-12-18):** XNU boot sampai SpringBoard di panel native 1080×2400; render UI lewat CoreAnimation → GLES/Mesa Panfrost di Mali-G76 (bukan Metal); root APFS dan kedua cryptex dibaca dari partisi `xnusys` lewat driver UFS *read-only*; touch FocalTech FT5452, tombol volume, tombol power, persentase baterai, dan status charger bekerja; Wi-Fi/CONNSYS terbukti sampai tahap E1 (STP full mode), sedangkan tahap E2 baru sampai mengirim `WIFI_START` — belum ada ack, radio belum aktif. Audio, modem, Bluetooth, kamera, dan sensor belum ada driver.

---

## Status yang terbukti di HP

| Komponen | Status dan bukti |
| :--- | :--- |
| **Boot & kernel** | XNU 22.5.0 boot di HP lewat `mtkloader`; GICv3, timer, dan userland Darwin berjalan sampai SpringBoard/`launchd.darwin`. |
| **Display** | OVL0 di `0x14008000`, framebuffer LK terukur di `0x7bd20000`, panel native **1080×2400** (`MiniIOMobileFramebuffer`). `fb_flip=1` memakai dua buffer gambar di DRAM dan menghilangkan garis tear. |
| **CPU** | Big cluster Cortex-A76 bisa dijalankan di **2002 MHz @ 1.100 V**; little cluster terbaca 1174 MHz. XNU memakai `cpus=4` selama bring-up. |
| **Storage (UFS)** | Driver UFSHCI **read-only** di `0x11270000` menemukan `xnusys` di LUN 2. Volume APFS "System", OS cryptex, dan App cryptex dibaca dari flash; userland berjalan dengan root di UFS. Operasi tulis ditolak (`EROFS`/`B_WRITE`), tidak ada dukungan menulis partisi. |
| **GPU / render** | Mali-G76 MC4 di `0x13040000` mencapai **step 6/6**; job `WRITE_VALUE` identity dan lewat page table GPU lulus. Clock 218 MHz (`mainpll_d5`), 420 MHz, dan 900 MHz (`MFGPLL`, VGPU 875 mV) terbukti di HP. CoreAnimation berjalan lewat **GLES/Mesa Panfrost zero-copy**, bukan driver Metal. |
| **Touchscreen** | FocalTech **FT5452** di I2C0 `0x38`, reset GPIO2, IRQ GPIO1, baca report lewat AP-DMA. Dengan polling GPIO 1 ms: **10/10 swipe pendek masuk**, tap Settings langsung, 0 error I²C. Koordinat dinormalisasi ke seluruh panel 1080×2400. |
| **Tombol** | Volume up/down lewat keypad `0x10010000` (setelah `KP_EN=1` dan debounce 1024), power lewat MT6359 `TOPSTATUS`. Volume HUD belum muncul karena userland minimal belum menyediakannya. |
| **Baterai & charger** | MT6359 BATON mendeteksi baterai hadir; persentase baterai (mis. 99%) dibaca lewat `RTC_AL_MTH` dan ditampilkan `HakiosBattery` (IOPMPowerSource). Status charger MT6360 (`CHG_EN`, `CHG_STAT`, `PWR_RDY`) terbaca **read-only**; belum ada fuel gauge/charging control. |

### Wi-Fi / CONNSYS MT6631

| Tahap | Status |
| :--- | :--- |
| **A — EMI + MPU** | **Terbukti.** Window EMI 4 MiB di `0xff000000` diambil XNU, remap `INFRACFG_AO` diprogram, MPU region 27 di-SET via SMC (`smc=0` dua kali). |
| **B — Power on/off** | **Terbukti.** Urutan vendor menyalakan CONNSYS (`IP_VER 0x10020600` cocok), lalu power-off dan restore penuh. |
| **C — ROM patch** | **Terbukti.** ROM patch MCU/BT/Wi-Fi (blob milik HP) disalin ke window EMI; MCU mencapai idle `0x1d1e`. |
| **D — WMT MAND** | **Terbukti.** BTIF polling + WAK, PDA MCU patch, `WMT_RESET`, `SET_CHIP_ID` (0x6785), dan `QUERY_A_DIE` berhasil. |
| **E1 — STP full mode** | **Terbukti.** `QUERY_STP` MAND → `SET_STP` opsi `0x01680EDB` → `QUERY_STP` full mode menjawab `0x01680edb`. |
| **E2 — firmware WLAN** | **Parsial.** v8/v9 mengunduh firmware lewat HIF/PDMA (HVR/FVR `0x8a00`, 3 ack `DOWNLOAD_CONFIG`, dua section EMI mismatch 0, TX HW ring 3 mengambil 14 paket) dan mengirim `WIFI_START` seq `0xe`. Namun **tidak ada `CMD_RESULT` untuk start**, `SW_SYNC0` tetap `0x4` (hanya `N9_DONE`), radio belum aktif, dan belum ada asosiasi/Apple80211. Power-off + restore tetap bersih. |

---

## Parsial, belum selesai, atau belum ada

- **Wi-Fi penuh:** driver WLAN, asosiasi, dan jaringan Darwin belum ada; penyebab hilangnya ack `WIFI_START` masih terbuka.
- **Bluetooth, modem/cellular (CCCI), audio (AFE + AW87xxx), kamera, torch, haptic, sensor, thermal, USB:** belum ada driver.
- **GPU:** bukan Metal. Buka/tutup aplikasi dan scroll masih punya biaya draw/shader/tekstur CoreAnimation di CPU; uji empat aplikasi pernah berhenti menggambar ~38 detik dengan sistem tetap hidup — penyebabnya belum tuntas.
- **Touch:** sisa delay scroll/transisi ada di jalur render, bukan di driver I²C (post→event median ~0,7 ms, p90 ~2,7 ms).
- **Return/guard:** timeout watcher pernah mengembalikan HP ke Android A, tetapi mekanisme *guarded return* belum diuji tuntas.

---

## Status HP uji dan peringatan

Perangkat uji: `D6K7PZ9HNNT8TCBU`. Per 2026-12-18 Android slot A sehat (`_a`, `sys.boot_completed=1`, KernelSU aktif), tetapi `boot_a` **masih berisi image XNU v9** yang chain-boot ke Android; restore stock dari `backup/2026-12-06-current/boot_a.img` (sha256 `1ea6e71e…f60bb2ee`) masih tertunda dan harus lewat fastboot yang dicapai dengan tombol fisik **Power + Volume Down**. BCB `misc` 32 byte pertama tetap nol.

- **Jangan** memakai `adb reboot bootloader` (menulis BCB `bootonce-bootloader`).
- **Jangan** mengandalkan `fastboot boot` di unit ini — LK memutus USB saat `Booting`; image uji ditulis ke slot boot dengan backup dan prosedur pemulihan.
- Jangan menulis `userdata`, `super`, `preloader`, `lk`, `nvram`, `persist`, atau partisi lain; driver UFS MT6785 sengaja read-only.
- Jangan meng-commit blob proprietary (firmware touch, CONNSYS/WLAN, audio) ke repo; firmware uji diambil dari `/vendor/firmware` milik HP sendiri.

---

## Build dan validasi

```sh
# Validasi struktur device/SoC/config
tools/hakios-device.py check rosemary

# Siapkan .config dan lihat driver yang dibangun
make rosemary_defconfig
make config

# Build kernel (butuh xnu-src + toolchain; lihat docs/getting-started/building.md)
make kernel

# Build loader rosemary
make loader DEVICE=rosemary
```

Payload uji yang dipakai di HP wajib menyertakan `system`:

```sh
python3 xnuloader/mkpayload.py -o build-payload.bin \
  kernel=hakios-kernel \
  system=userland/flashboot.apfs \
  ramdisk=userland/root.apfs
```

Artefak build (`hakios-kernel`, `output/`, `logs/`, `backup/`, payload, image boot) bersifat lokal dan tidak dilacak git. Detail boot-arg dan urutan build ada di [`AGENTS.md`](AGENTS.md).

---

## Struktur repo

```text
devices/rosemary/        # layer perangkat: config, loader.h, status device
mtk/mt6785/drivers/      # driver MT6785: input, storage, gpu, wifi, power
mtk/mt6785/configs/      # fragment config SoC MT6785
mtk/loader/              # mtkloader: chainloader XNU
mtk/tools/               # chainboot, unpack/repack, tooling image
xnu/                     # patch/header/tambahan kernel XNU (MiniIOMobileFramebuffer, dll.)
userland/                # userland Darwin minimal, hook display/input/touch
xnuloader/               # packer payload Mach-O XNU
docs/                    # docs/wifi-mt6785.md, boot-args, dan dokumen teknis lain
AGENTS.md                # sumber kebenaran status + log progres
```

Repo ini masih memuat layer MT6768/MT6833 dari upstream sebagai referensi struktur; target aktif dan satu-satunya yang statusnya dicatat di sini adalah **rosemary (MT6785)**.

---

## Lisensi

Komponen kernel XNU tunduk pada **Apple Public Source License (APSL 2.0)**. Driver platform MediaTek, loader shim, dan layer perangkat berlisensi **MIT License**.
