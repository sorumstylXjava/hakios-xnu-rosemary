# AGENTS.md — Port HakiOS/XNU ke Xiaomi Redmi Note 10S (`rosemary`, MT6785)

> Dokumen ini adalah sumber kebenaran port ini. Setiap agen yang bekerja di repo ini **wajib** membacanya
> sebelum mengubah kode, dan **wajib** menulis progres + temuan baru ke sini.
>
> Status: **XNU 22.5 boot di HP rosemary, UI SpringBoard tampil, touch FT5452 versi sebelumnya bekerja,
> dan Mali-G76 mencapai step 6/6** (2026-12-07–09). CoreAnimation lewat GLES/Panfrost dan jalur
> `mainpll_d5` sudah tercatat di pstore; ini bukan driver Metal dan belum ada pengukuran pacing
> Settings → Home. Image audit 2026-12-10 juga mencapai SpringBoard di HP; touch belum sempat
> dites, dan Android A dipulihkan manual setelah reset watcher masuk fastboot (§11).
> Uji 120 s berikutnya melaporkan touch lebih lambat dan kadang tidak merespons, tetapi kali ini
> Android A kembali sendiri setelah timeout watcher. Uji diagnostik berikutnya menangkap jeda
> `DOWN` → `MOVE` dan kembali ke fastboot, lalu Android A dipulihkan manual. Sampling GPIO 1 ms
> kemudian membuat 10/10 swipe pendek masuk; sisa delay scroll dan jeda pindah aplikasi belum
> dijelaskan. Guarded return belum diuji (§11).
> Wi-Fi MT6631 sudah melewati tahap A–E1 dari XNU (window EMI + MPU region 27, power-on vendor,
> ROM patch, WMT MAND dengan PDA MCU patch, dan STP full mode `0x01680EDB`). Tahap E2 v8/v9
> (2026-12-18) sudah mengunduh firmware WLAN lewat HIF/PDMA sampai `WIFI_START` di HP, tetapi
> CMD_RESULT untuk start tidak datang dan `SW_SYNC0` tetap `0x4` (belum `0x6`); radio belum.

Tanggal mulai: 2026-12-05
Repo kerja: `/home/java/XNU-Kernel-MT6785` (clone dari fork, branch `mtk`)
Upstream asli: https://github.com/oosexgang/hakios-xnu-kernel (branch `mtk`)

---

## 1. Aturan Anti-Halusinasi Hardware (Strict Hardware Grounding)

- **DILARANG MENEBAK** alamat register MMIO, nomor IRQ, clock ID, atau pin GPIO.
- Setiap konstanta hardware wajib merujuk langsung pada file Device Tree (`*.dts` / `*.dtsi`) atau header
  kernel Linux resmi dari `android_kernel_xiaomi_mt6785`.
- Jika alamat register tidak ditemukan di sumber referensi, **BERHENTI** dan tanyakan kepada pengguna—jangan
  pernah mengisi dengan nilai dummy atau asumsi dari SoC MediaTek seri lain (seperti MT6833/MT6765).

## 2. Referensi Kode & Pola Porting

- Gunakan struktur driver dari `ios-begonia` (MT6785) sebagai pola utama untuk inisialisasi UFS, tombol
  fisik (keypad), framebuffer (OVL0), dan GICv3.
- Jangan menyalin kode secara membabi buta dari repo `MT6833` karena banyak implementasinya berupa stub
  tidak fungsional.

## 3. Target Perangkat Keras (Xiaomi Redmi Note 10S / rosemary)

- **SoC:** MediaTek MT6785V/CD (Helio G95)
- **Memory Layout:** Base `0x40078000`, Kernel `0x40080000`, Boot partition `64 MB` (A/B slot).
- **Peripherals Terverifikasi:**
  - Interrupt Controller: `GICv3`
  - Storage: UFS di `0x11270000` (IRQ `104`)
  - Display: OVL0 di `0x14008000`, resolusi `1080x2400`
  - Input: Keypad di `0x10010000`, Touch Goodix GT9885 / FocalTech di `I2C0`
  - GPU: Mali-G76 MC4 di `0x13040000` (Prioritas rendah: gunakan framebuffer sederhana dulu sebelum
    menyentuh akselerasi 3D)
  - PMIC: `MT6359`

- **Smoke audit 2026-12-10:** SpringBoard tampil pada panel native 1080×2400, GPU memakai
  `mainpll_d5`, dan MT6359 mendeteksi baterai hadir tanpa menyediakan persentase ke UI.
  Watcher mereset XNU; perangkat masuk fastboot dan pengguna kembali ke Android A secara manual (§11).
- **Uji 120 s dengan kernel audit yang sama:** touch terlambat/kadang tidak merespons menurut
  pengguna. Watcher mereset XNU; Android A kembali otomatis pada run ini, belum terbukti konsisten (§11).
- **Uji diagnostik FT5452:** swipe pendek sering tidak masuk, Settings lambat terbuka, dan
  keluar aplikasi kadang butuh dua swipe. Watcher mereset ke fastboot; pengguna kembali ke
  Android A manual (§11).
- **Uji sampling 1 ms:** 10/10 swipe pendek masuk, tap Settings langsung, buka/tutup aplikasi
  responsif; scroll masih terasa lambat dan swipe tepat setelah pindah aplikasi sempat tidak
  merespons ~1 detik. Masih beberapa ms di belakang Android (§11).

## 4. Alur Pengembangan & Validasi Bertahap

- **Tahap 1 (Minimal Boot):** Fokus hanya pada `early_console` / framebuffer, GICv3, timer, dan tombol
  fisik hingga kernel bisa booting ke ramdisk minimal tanpa panic.
- **Tahap 2 (Storage):** Implementasikan driver UFS dalam mode **READ-ONLY** terlebih dahulu untuk mencegah
  korupsi partisi sistem/userdata Android asli di perangkat.
- **Wajib Verifikasi:** Setiap perubahan struktur direktori atau config harus divalidasi dengan menjalankan
  `tools/hakios-device.py check rosemary` dan uji kompilasi `make rosemary_defconfig`.
- **Uji perangkat JANGAN satu-satu (_instruksi pengguna 2026-12-16, dicatat):_** gabungkan semua
  langkah yang sudah siap dalam **satu image / satu boot** dengan logging per-step, supaya satu run
  menghasilkan diagnostik lengkap (termasuk lanjut ke poll/event berbatas walau satu step gagal).
  Jangan membuang siklus flash/boot per sub-step kalau bisa dibuktikan sekaligus; sub-step terpisah
  hanya bila memang saling meniadakan atau urutan-nya belum aman.

## 5. Tiga Tips Tambahan (dari AI lain, disimpan apa adanya)

1. **Kunci Mode UFS ke Read-Only di Awal:** pastikan driver UFS benar-benar menolak operasi write (`EROFS`)
   di tahap awal. Salah tulis blok di UFS bisa membuat partisi vital HP (seperti `nvram` atau `preloader`)
   korup.
2. **Jangan Sentuh Mali-G76 Dulu:** meskipun alamat `0x13040000` sudah dicatat, nonaktifkan inisialisasi
   GPU Mali-G76 di awal dan murni pakai simple framebuffer (OVL0 `0x14008000`) yang sudah disiapkan
   bootloader bawaan Xiaomi.
3. **Verifikasi Alamat Memori Boot (`0x40078000` vs `0x40080000`):** pastikan `BOARD_KERNEL_OFFSET` dan
   `BOARD_RAMDISK_OFFSET` di header `boot.img` bawaan rosemary. Offset kernel ARM64 biasanya
   `0x00080000` relatif terhadap base (`0x40000000 + 0x00080000 = 0x40080000`).

> Konsekuensi aturan di atas untuk pekerjaan saat ini:
> - Driver UFS **hanya membaca**; strategy routine menolak `B_WRITE`, `open(FWRITE)` mengembalikan `EROFS`.
> - Tampilan tetap memakai OVL0; bring-up Mali di layer MT6785 hanya berjalan jika `mali=1`.
> - Alamat kernel/ramdisk/DTB **belum final** sampai `boot.img` stock rosemary diberikan dan header-nya
>   diperiksa. Nilai yang dipakai sekarang berasal dari `BoardConfig.mk`, bukan dari tebakan.

---

## 6. Semua Bahan/Link yang Diberikan Pengguna

| # | Link | Branch | Isi / kegunaan |
|---|---|---|---|
| 1 | https://github.com/oosexgang/hakios-xnu-kernel | `mtk` (default `common`) | **Repo XNU asli HakiOS.** Sumber kode kernel, loader, driver MT6768, tools. Fork di bawah adalah turunannya |
| 2 | https://github.com/AnkitChoudhary-1/Hackios-mt6833-port | `mtk` | Fork MT6833 (POCO M4 5G `light`). Dipakai sebagai contoh struktur, **bukan** sumber driver |
| 3 | https://github.com/xiaomi-mt6785-dev/android_kernel_xiaomi_mt6785 | `lineage-23.0` (4.14.356) / `lineage-24.0` (4.19.325) | Kernel MT6785. **ROM 4.14 yang terpasang → pakai `lineage-23.0`**; `lineage-24.0` (4.19) hanya pembanding. Sumber DTS, defconfig, dan driver vendor |
| 4 | https://github.com/LineageOS/android_device_xiaomi_rosemary | `lineage-23.0` | **Device tree Android rosemary yang benar untuk ROM 4.14.** Sumber partisi, boot layout, panel/touch, proprietary files. Nilai `BoardConfig.mk` sudah dicek identik dengan `AGENTS.md` (lihat §6.1.1) |
| 5 | https://github.com/tuxymuxy/ios-begonia | `main` | Port XNU MT6785 di Redmi Note 8 Pro (`begonia`). Referensi implementasi UFS, touch, GPU probe, loader |
| 6 | https://github.com/TheMuppets/proprietary_vendor_xiaomi_rosemary | `lineage-23.0` | **Vendor tree rosemary yang benar untuk ROM 4.14** (blob proprietary). Firmware touch Goodix/FocalTech, WiFi/BT MT6631, audio AW87xxx, haptic AW8622, panel PQ XML, audio_param. File penting diambil per-file ke `/home/java/rosemary-refs/lineage-23.0/`; **tidak boleh di-commit**. Clone lama sorumstylXjava `lineage-24.0` di `/home/java/vendor-rosemary` hanya pembanding dan **bukan** acuan |
| 7 | https://github.com/Dracen-W/Mali-G52 | `main` | **Referensi tambahan** (diberikan pengguna 2026-12-06): driver Mali XNU untuk MT6768/G52 + salinan pin `linux-panfrost`. **Bukan acuan register MT6785**; dipakai hanya untuk membandingkan urutan bring-up dan fakta panfrost yang tidak bergantung SoC (quirk G76, arti `JOB_INT_MASK=0`, normalisasi proteksi). File yang dibaca disimpan di `/tmp/opencode/mali-g52-ref/` |

### 6.1 File yang sudah diambil/dibaca

**Clone lokal kernel MT6785 (2026-12-10):** `/home/java/android_kernel_xiaomi_mt6785`,
branch `lineage-23.0`, commit `a5f47f1ec6ca9f35345454ed7dd42e9882eafc91` (4.14.356). Dipakai
sebagai sumber keypad (`drivers/input/keyboard/mediatek/kpd.c`), battery meter/FGADC
(`drivers/power/supply/mediatek/battery_meter.c`), dan CPU/GPU OPP. Bukan acuan register MT6785
untuk driver XNU sampai dicek ke DTS/header.

**Kernel MT6785 (`android_kernel_xiaomi_mt6785`; untuk ROM 4.14 pakai **`lineage-23.0`**,
4.14.356 — `lineage-24.0` 4.19.325 hanya pembanding):**
- `arch/arm64/boot/dts/mediatek/mt6785.dts` — peta register SoC (6372 baris di `lineage-24.0`,
  6056 baris di `lineage-23.0`; node kunci sama: UFS `0x11270000`, OVL0 `0x14008000`,
  keypad `0x10010000`, GIC `0x0c000000`/`0x0c040000`)
- `arch/arm64/boot/dts/mediatek/rosemary.dts` — konfigurasi board, panel, charger, AW87xxx
- `arch/arm64/boot/dts/mediatek/rosemary/cust.dtsi` — I2C, GPIO, touch, sensor
- `arch/arm64/boot/dts/mediatek/touchscreen.dtsi` — Goodix GT9885 di I2C0
- `arch/arm64/boot/dts/mediatek/cust_aw87xxx_audio.dtsi` — smart PA AW87xxx di I2C9
- `arch/arm64/configs/rosemary_defconfig` — 403 baris

> Catatan branch: `lineage-20` = 4.14.326, `lineage-22.2`/`lineage-23.0` = 4.14.356,
> `lineage-23.1`/`23.2`/`24.0` = 4.19.325. HP menjalankan 4.14.332-perf; yang dipakai sebagai
> acuan 4.14 adalah `lineage-23.0`. Layout pstore 4.14 sama di `lineage-20` dan `lineage-23.0`
> dan cocok dengan `/proc/iomem` HP (§7.9.2).

**Device tree Android (`LineageOS/android_device_xiaomi_rosemary`, `lineage-23.0` — acuan ROM 4.14;
clone sorumstylXjava `Device_xiaomi_rosemary_1` `lineage-24.0` hanya pembanding):**
- `BoardConfig.mk` — boot layout, ukuran partisi, A/B
- `device.mk`, `lineage_rosemary.mk`
- `rootdir/etc/fstab.mt6785` — daftar partisi
- `proprietary-files.txt`, `proprietary-firmware.txt`
- `recovery/root/init.recovery.mt6785.rc`, `rootdir/etc/init.mt6785.rc`, dll.

File penting sudah diambil per-file (tanpa clone) ke `/home/java/rosemary-refs/lineage-23.0/`;
provenance + commit ada di `/home/java/rosemary-refs/README.md`.

**Begonia (`ios-begonia`, `main`):**
- `README.md`, `STATE.md`, `BOOT_INSTRUCTIONS.md`, `FINAL_BOOT_INSTRUCTIONS.md`, `FINAL_SOLUTION.md`, `README_FLASH_Metal.md`
- `docs/PORTING.md`, `docs/STORAGE.md`, `docs/TOUCH.md`, `docs/GPU.md`, `docs/CPU.md`, `docs/PROCESS.md`, `docs/METAL_INTEGRATION_REVIEW.md`
- `boot/xnu_loader.c`, `boot/ufs_probe.c`, `boot/board_probe.c`, `boot/probe.c`, `boot/watcher.c`
- `kernel/bsd/dev/begonia_ufs.c`, `begonia_buttons.c`, `begonia_touch.c`, `begonia_mali_probe.c`
- `firmware/mu/Platforms/Xiaomi/begoniaPkg/**`

**Vendor tree (`TheMuppets/proprietary_vendor_xiaomi_rosemary`, `lineage-23.0` — acuan ROM 4.14;
clone sorumstylXjava `lineage-24.0` di `/home/java/vendor-rosemary` hanya pembanding):**
- `rosemary-vendor.mk` — daftar lengkap blob + tujuan copy
- `proprietary/vendor/firmware/` — 1.726 file; yang penting untuk port:
  - `gt9886_firmware_6785a4.bin`, `gt9886_firmware_6785ae.bin`, `gt9886_cfg_6785v96.bin`,
    `gt9886_cfg_6785v99.bin`, `gt9886_cfg_gt9885v1.bin`, `goodix_firmware.bin`, `goodix_cfg_group.bin`
  - `focaltech_ts_fw_samsung.bin` (varian FocalTech)
  - `soc1_0_patch_mcu_2a_1_hdr.bin`, `soc1_0_ram_bt_2a_1_hdr.bin`, `soc1_0_ram_mcu_2a_1_hdr.bin`,
    `soc1_0_ram_wifi_2a_1_hdr.bin`, `WIFI_RAM_CODE_soc1_0_2a_1.bin`, `WMT_SOC.cfg`, `BT_FW.cfg`
    (CONNSYS/WiFi/BT MT6631)
  - `aw87xxx_pid_59_*.bin`, `aw87xxx_pid_5a_*.bin`, `aw87xxx_vmax_*.bin` (smart PA)
  - `aw8622_*_cfg.bin` (haptic)
- `proprietary/vendor/etc/` — **tiga** varian panel XML: `dsi_panel_k7_38_0c_0a_fhdp_video_mi.xml`,
  `dsi_panel_k7_44_06_0b_fhdp_video_mi.xml`, `dsi_panel_k7_44_0e_0b_fhdp_video_mi.xml`. Nama file
  menyebut video mode (bertentangan dengan `atag,videolfb-lcmname` yang cmd mode — dicek saat unit hidup)
- `proprietary/vendor/etc/audio_param/**` — parameter audio MediaTek
- `proprietary/vendor/etc/init/init.wlan_drv.rc`, `init.wmt_drv.rc` — urutan load WMT/WiFi

### 6.1.1 Hasil verifikasi per-file lineage-23.0 vs nilai yang dipakai (2026-12-06)

Diambil per-file lewat GitHub raw (bukan clone) dari commit device tree
`5a7501716d1d32d10e39a9cd6c41587a6fac8f40` dan vendor `81cedc90768d42035dbc53a53679de37b667923d`.

- `BoardConfig.mk` lineage-23.0 **identik** dengan tabel §7.9: base `0x40078000`, page `2048`,
  kernel offset `0x8000`, ramdisk offset `0x07c08000`, DTB offset `0x0bc08000`, boot 64 MB,
  dtbo 8 MB, super `9126805504`, A/B, cmdline `bootopt=64S3,32N2,64N2`. **Tidak ada angka boot
  yang perlu diganti.**
- Firmware touch `focaltech_ts_fw_samsung.bin` + semua file Goodix **identik** → driver touch
  tidak berubah.
- Panel XML (ketiga varian yang ada di kedua tree) **identik** → tidak ada perubahan panel.
- `WMT_SOC.cfg` dan `BT_FW.cfg` **identik**.
- **Berbeda**: `soc1_0_ram_wifi_2a_1_hdr.bin` dan `WIFI_RAM_CODE_soc1_0_2a_1.bin`
  (lineage-23.0 vs lineage-24.0). Untuk tahap WiFi/BT (§10 baris 10) pakai versi lineage-23.0
  yang ada di `/home/java/rosemary-refs/lineage-23.0/vendor/firmware/`.

**Fork MT6833 (`Hackios-mt6833-port`, `mtk`):**
- `devices/light/boot.log`, `devices/light/hardware_specs.md`, `devices/light/plan.md`, `devices/light/roadmap.md`
- `devices/light/device.conf`, `devices/light/configs/light_defconfig`, `light.config`
- `devices/light/poco_m4_5g.dts`, `poco_m4_5g.dtb`, `poco_m4_5g_dtbo.dtb`
- `mtk/mt6833/**` (driver UFS, keys, Mali, audio, touch, CONNSYS, CCCI)
- `mtk/loader/**`, `mtk/tools/**`, `devices/manifest.conf`
- `docs/**` (termasuk `driver-review/storage.md`, `driver-review/input.md`, `driver-review/gpu-display.md`, dll.)

### 6.2 Dokumen HakiOS yang sudah dibaca di repo kerja

`README.md`, `docs/concepts/architecture.md`, `docs/configs.md`, `docs/install.md`,
`docs/install-safe.md`, `docs/dual-boot.md`, `docs/legal-review.md`, `docs/porting/repositories.md`,
`docs/porting/drivers.md`, `docs/drivers-config.md`, `mtk/README.md`, `drivers/README.md`.

---

## 7. Peta Hardware Rosemary (dari DTS + BoardConfig)

Semua nilai di bawah punya sumber. Jangan ganti tanpa memperbarui kolom “Sumber”.

### 7.1 CPU, interrupt, timer

| Item | Nilai | Sumber |
|---|---|---|
| CPU | 2× Cortex-A76 (core 6–7) + 6× Cortex-A55 (core 0–5) | `mt6785.dts` `cpu*` node; `soc.conf` |
| GIC | GICv3 distributor `0x0c000000` (size `0x40000`), redistributor `0x0c040000` (size `0x200000`), INT_POL `0x0c53a650` (size `0x50`) | `mt6785.dts` `gic: interrupt-controller` |
| PPI | GIC_PPI 9, level high (maintenance interrupt) | `mt6785.dts` `interrupts = <GIC_PPI 9 ...>` |
| Sysirq | `mediatek,mt6577-sysirq` | `mt6785.dts` `sysirq` |

### 7.2 Storage (UFS)

| Item | Nilai | Sumber |
|---|---|---|
| UFSHCI | `0x11270000`, size `0x2300` | `mt6785.dts` `ufshci@11270000` |
| UFS IRQ | `GIC_SPI 104`, level low | sama |
| UFS PHY | `0x11fa0000`, size `0xc000` | `mt6785.dts` `ufsphy` |
| Compatible | `mediatek,mt8183-ufshci` / `mediatek,mt8183-ufsphy` | sama |
| Clock | `INFRACFG_AO_UFS_CG`, `UNIPRO_SCK_CG`, `UFS_MP_SAP_BCLK_CG`, `AES_UFSFDE_CG` | sama |
| Reset | `hci_rst`, `unipro_rst`, `crypto_rst` | `mt6785.dts` `infra_rst` |
| Mode port | **READ-ONLY** di tahap 1–2 | Aturan §5 tip 1 |

### 7.3 Display + framebuffer

| Item | Nilai | Sumber |
|---|---|---|
| MMSYS | `0x14000000`, size `0x1000` | `mt6785.dts` `mmsys_config` |
| OVL0 | `0x14008000`, size `0x1000`, IRQ 249 | `mt6785.dts` `disp_ovl0@14008000` |
| OVL0 2L | `0x14009000`; OVL1 2L `0x1400a000` | sama |
| DSI0 | `0x14014000`, IRQ 260 | `mt6785.dts` `dsi0` |
| Mutex | `0x14016000`, IRQ 241 | `mt6785.dts` `mm_mutex@14016000` |
| Panel | `nt35695_fhd_dsi_cmd_truly_rt5081_drv`, 1080×2400 | `rosemary.dts` `atag,videolfb-lcmname`; **dikonfirmasi** di DTBO stock |
| LK framebuffer | `0x7e605000`, vram `0x017e8000`, fps `6000`, `islcmfound=1`, `islcm_inited=0` | `rosemary.dts` `chosen`; **dikonfirmasi** di DTBO stock (``atag,videolfb-fb_base_l = "~`P"``) |
| LK FB pitch | 1080×4 = 4320, LK align ke 32 → 4352 (perlu konfirmasi log) | turunan resolusi; dicek saat boot |
| OVL0 layer0 | CON `0x30`, PITCH `0x44`, ADDR `0xf40` | `ios-begonia/boot/xnu_loader.c` |

> Catatan: MT6768 punya OVL0 di `0x1400b000`; MT6785 **bukan** di situ. Loader harus memakai
> `0x14008000`, kalau tidak ia membaca register RDMA0 dan framebuffer tidak akan ditemukan.
>
> Catatan 2: properti `atag,videolfb-*` **tidak ada di DTB dalam `boot.img` stock** — hanya di
> `dtbo.img` (fragment@8 → `chosen`). Jadi loader tidak bisa mengambilnya dari DTB yang dioper LK
> kalau DTBO tidak ikut diterapkan; nilai di `devices/rosemary/loader.h` adalah salinan dari DTBO stock.
>
> Catatan 3 (referensi begonia, SoC sama): `ios-begonia/boot/xnu_loader.c` baris ±95–120 adalah
> acuan logika display yang sudah terukur di MT6785. Ia membaca OVL0 `0x14008000`, memilih layer 1
> (`SRC_CON` `0x2c` bit 2; CON `0x50`, PITCH `0x64`, ADDR `0xf60`, DIM `0x58`) atau layer 0
> (bit 1; CON `0x30`, PITCH `0x44`, ADDR `0xf40`, DIM `0x38`), memvalidasi format ARGB8888
> (`(CON>>12)&0xf == 2`), `DIM == 0x09240438` (1080×2340), pitch 4320, dan addr di
> `[0x7d000000, 0x80000000)`; lalu `CON &= ~0x100` (alpha off) dan mengisi boot video dari layer
> itu. Port ini sudah meniru: `display_find()` + `display_alpha_off()` (bit `0x100`) dan boot video
> dari `fb_base`/`fb_pitch`; rosemary 1080×2400 → DIM `0x09600438`, pitch 4352 (LK align 32).
> **Tidak ada driver display terpisah di begonia** — XNU memakai `MiniIOMobileFramebuffer` yang
> sama, jadi tidak ada yang bisa "diambil" selain logika loader ini. Kalau tampilan rosemary masih
> gagal, bandingkan validasi OVL (format/DIM/pitch) dan urutan `display_alpha_off` dengan begonia,
> bukan mencari driver lain.

### 7.4 Touch

| Item | Nilai | Sumber |
|---|---|---|
| I2C0 | `0x11007000`, AP-DMA `0x11000080`, 400 kHz open-drain | `mt6785.dts` `i2c0`; `rosemary/cust.dtsi`; DTBO stock; layout v2 `i2c-mtk.{c,h}` |
| Goodix | GT9885, alamat `0x5d`, driver family `gt9886`; firmware `gt9886_firmware_6785a4.bin` / `6785ae.bin`, cfg `gt9886_cfg_6785v96.bin` / `v99.bin` / `gt9885v1.bin` | `touchscreen.dtsi`; DTBO stock; vendor tree `proprietary/vendor/firmware/` |
| IRQ GPIO | GPIO 1 input dengan pull-up; vendor FT5452 memakai falling-edge GPIO EINT, tidak ada IRQ GIC khusus untuk pin ini | `touchscreen.dtsi`; `pinctrl-mt6785.c` PU/PD; `FT3518/focaltech_core.c` |
| Reset GPIO | GPIO 2, active low; isi latch DOUT sebelum DIR_SET | `touchscreen.dtsi`; `FT3518/focaltech_core.c`; `pinctrl-paris.c` GPIO output |
| Panel max | X 1080, Y 2400, 10 jari | `touchscreen.dtsi`; DTBO stock (FocalTech menulis 1080×2399) |
| FocalTech | **node `touch@0` di I2C0 `0x38` juga `status = "okay"`**; firmware `focaltech_ts_fw_samsung.bin`; unit memakai salah satu dari Goodix/FocalTech, harus dicek di unit | `touchscreen.dtsi`; DTBO stock; vendor tree |
| Unit rosemary | **FocalTech FT5452**, IC ID `0x5452`, FW `11`, IRQ Linux 24, batas koordinat `1079`/`2399`, 10 jari; Goodix `0x5d` tidak ter-bind. Polling level 1 ms membuat 10/10 swipe pendek masuk (989 event, 0 error I²C); 4 ms hanya 124 event dan satu jeda `DOWN` → `MOVE` 743 ms. Sisa beberapa ms vs Android belum diukur | log Android 2026-12-06; uji 2026-12-10, §11 |

### 7.5 Tombol, PMIC, power

| Item | Nilai | Sumber |
|---|---|---|
| Keypad | `0x10010000`; `KP_MEM1` offset `0x04`; bit 0 = volume up, bit 1 = volume down (clear = ditekan) | `mt6785.dts` `kp@10010000`; `begonia_buttons.c`; `mtk_keys.c` |
| PWRAP | `0x1000d000`; WACS2 `0xc20/0xc24/0xc28`; di `WACS2_RDATA`, bit 22 = `INIT_DONE2`, bit 23 = `SYS_IDLE2`. Tunggu FSM idle, bersihkan `WFVLDCLR` lama, lalu baca dengan bit WRITE clear | `mt6785.dts` `pwrap@1000d000`; `pmic_wrap/mt6785/pwrap_hal.{c,h}` |
| PMIC | MT6359 | `mt6785.dts` `mt6359-pmic` |
| Power key | `TOPSTATUS` `0x2a`, bit 1 (`PWRKEY_DEB`), clear = ditekan | `begonia_buttons.c` (diukur di MT6785) |
| BATON | MT6359 `ANA_CON0 0xe08`, `ANA_MON0 0xe0a`, `CON1 0xe8a`, `CON2 0xe8c`. Pakai `AD_BATON_UNDET` hanya saat `RG_BATON_EN` aktif, bukan test mode, dan `BATON_DEB_VLD` serta sampel stabil. TDET bukan syarat; tidak ada persentase baterai | `include/linux/mfd/mt6359/registers.h`; `mt6359/v1/pmic_initial_setting.c` |
| I2C5 | `0x11016000`, AP-DMA `0x11000500`; DTS minta 3,4 MHz HS push-pull, profil vendor dengan `clk26m / 5` memberi fase HS nominal 2,6 MHz | `mt6785.dts` `i2c5`; `rosemary/cust.dtsi`; `i2c-mtk.c` `i2c_set_speed()` |
| MT6360 PMU | `0x34`, IRQ GPIO 16; probe opt-in hanya baca `DEV_INFO 0x00`, `CHG_CTRL2 0x12`, `CHG_STAT 0x4a`, `CHG_STAT1 0xe0` dengan combined byte read, tanpa CRC8 atau perubahan charging | `rosemary/cust.dtsi` `subpmic@34`; `mt6360_pmu_i2c.c`; `mt6360_pmu{,_chg}.h` |
| MT6360 LDO | `0x64`, LDO2 VTP tetap 2,8 V (`VSEL 0x15` = `0x8a`, `ENABLE 0x11` bit 6). Tulisan satu register: register, data, CRC8, `0`; baca balik dengan CRC8 sebelum melepas reset | `mt6360_ldo_i2c.c`; `i2c-core-smbus.c` `I2C_SMBUS_I2C_BLOCK_DATA` |

### 7.6 Audio

| Item | Nilai | Sumber |
|---|---|---|
| AFE | `0x11210000`, IRQ 184 | `mt6785.dts` `afe@11210000` |
| Audio SRAM | `0x11211000`, size `0x18000` | `mt6785.dts` `audio_sram` |
| Smart PA | AW87xxx di I2C9: `0x58` (channel 1), `0x5B` (channel 0), reset GPIO 24; firmware PID `0x59` dan `0x5a` | `rosemary.dts`; `cust_aw87xxx_audio.dtsi`; vendor tree `aw87xxx_pid_59_*.bin`, `aw87xxx_pid_5a_*.bin` |
| Haptic | AW8622, firmware `aw8622_*_cfg.bin` | vendor tree `proprietary/vendor/firmware/` |

### 7.7 GPU (opt-in)

| Item | Nilai | Sumber |
|---|---|---|
| Mali | `0x13040000`, size `0x10000`, IRQ 309–313 | `mt6785.dts` `mali@13040000` |
| MFG DFP | `0x13020000` (`mfg_dfp_60`), bukan `0x13000000` | `mt6785.dts` `mfg_dfp_60@13020000` |
| MFG config | `0x13fbf000` (`mfgcfg`, syscon); gate `BG3D` bit 0, CLR `0x008` / SET `0x004` | `mt6785.dts` `mfgcfg@13fbf000`; `clk-mt6785.c` |
| SPM power status | `PWR_STATUS 0x160`, `PWR_STATUS_2ND 0x164` (bukan `0x180/0x184` — itu `SPM_TWAM_CURR_STA0/1`). `POWERON_CONFIG_EN 0x000` = `0x0b160001` (project code `0xb16` di bit 31:16, `BCLK_CG_EN` bit 0) | `mtk_spm_reg.h`; `begonia_mali_probe.c` (diukur di MT6785) |
| MFG domains | MFG0 `0x328` bit 4, MFG1 `0x32c` bit 7 (2 bank SRAM), MFG2 `0x330` bit 20, MFG3 `0x334` bit 22, MFG4 `0x338` bit 23, MFG5 `0x350` bit 13 | `clk-mt6785-pg.c` |
| Bus protection | `PROTECTEN` SET/CLR/STA `0x2a0/0x2a4/0x228`; `PROTECTEN_1` `0x2a8/0x2ac/0x258`; step 1 = bit 19–21, step 2 = bit 21–22 | `clk-mt6785-pg.c`; `begonia_mali_probe.c` |
| mfg_sel | `CK_CFG_3` `0x50`, SET `0x54`, CLR `0x58`; shift 16, width 2, gate bit 23 active-low, update `0x004` bit 14. Parent 0 `clk26m`, 1 `mfgpll_ck`, 2 `univpll_d3`, 3 `mainpll_d5` | `clk-mt6785.c` `TOP_MUX_MFG` / `mfg_parents` |
| Clock bring-up | `clk26m` (parent 0) untuk awal/fallback. `mali_mhz=218` memilih parent 3 `mainpll_d5` (nominal 218,4 MHz) hanya jika VGPU terbaca stabil dan ≥ 575 mV (`VGPU_MIN_VOLT`, bukan OPP); tanpa memprogram PLL | `clk-mt6785.c`; `mtk_gpufreq_core.h/.c`; §11 |
| VGPU dan OPP | Dua pasang bacaan stabil `BUCK_VGPU11_DBG0 0x15a6` / `ELR0 0x15ac`; ambil selector terendah (`400000 + vsel·6250` µV), jangan ubah rail. OPP kernel vendor 900→320 MHz (875→625 mV); permintaan PLL di atas 218 MHz butuh OPP yang memenuhi batas clock/tegangan | `include/linux/mfd/mt6359/registers.h`; `mt6359-regulator.c`; `mtk_gpufreq_core.h/.c` |
| MFGPLL (belum lolos uji perangkat) | `apmixed@1000c000` CON0 `0x250`, CON1 `0x254` (POSDIV 26:24, PCW 21:0), PWR_CON0 `0x25c`. Sebelum memilih parent 1, periksa POSDIV/PCW dan dua bacaan ABIST 25 `AD_MFGPLL_CK` (pengali 2) | `mt6785.dts`; `clk-pll.c`; `clk-mt6785.c` `mt_get_abist_freq()`; `clkdbg-mt6785.c`; `mtk_gpufreq_core.c` |
| Quirk G76 | `GPU_SHADER_CONFIG 0xf04` `SC_TLS_HASH_ENABLE` bit 17; `GPU_JM_CONFIG 0xf00` IDVS group size `0xf << 16`. `hw_issues_g76 = 0` → tanpa quirk `SC_LS_*` | `panfrost_gpu.c` `init_quirks()`; `panfrost_features.h` / `panfrost_regs.h` |
| Status | **Berjalan di HP 2026-12-08** dengan boot-arg `mali=1`: `GPU_ID 0x72110000` (Mali-G76 r0p0), 4 shader core, tiler+L2 powered; job WRITE_VALUE identity **dan** lewat page table GPU berhasil (`0xc0ffee01`); `came up to step 6 of 6`, IOKit `HakiosMali` start. Log: `logs/xnu-2026-12-08-mali-step6.log` (`91518b31…`). Probe loader `GPU_PROBE=1` tidak dipakai lagi (gagal awal, belum dipisahkan) | log pstore 2026-12-08; §11 |

### 7.8 CONNSYS, modem, sensor

| Item | Nilai | Sumber |
|---|---|---|
| CONNSYS | `0x18002000` | `mt6785.dts` `consys@18002000` |
| Snapshot AP CONNSYS | Opt-in `mtk_connsys_probe=1`, hanya baca SPM `0x160/0x164` bit 1 dan control `0x320`, plus request/ack proteksi INFRACFG `0x220/0x228` bit 13/14/18 dan `0x250/0x258` bit 10. Tidak membuka proteksi, menghidupkan domain, atau membaca MMIO radio | `clk-mt6785-pg.c`; `connectivity/common/common_main/platform/include/mt6785.h`; `mt6785.dts` |
| Siklus AP terisolasi | Opt-in `mtk_connsys_ap_cycle=1` (kernel) atau `-DCONNSYS_AP_CYCLE=1` (loader, meng-include `.c` yang sama): reset MCU ditahan → SET proteksi 13\|18, 14, 10 (ACK tiap langkah) → `PWR_ON` + `PWR_ON_2ND` → tunggu kedua status → matikan lagi → reset dikembalikan. Isolasi, clock gate, dan proteksi tidak pernah dilepas; ACK gagal = berhenti sebelum power. **Lolos di HP 2026-12-11**: `req = ack = 0x46000/0x400`, lalu `ctrl 0x12` dan `status 0x434d/0x4d` lagi. Supply/XO/pinmux/CCIF/firmware tidak disentuh | `clk-mt6785-pg.c`; `hakios.mtk6785_connsys_ap.c`; §11 |
| EMI CONNSYS | Window 4 MiB, 16 MiB aligned, `no-map`, di bawah 2 GiB (DT `consys-reserve-memory`). Remap AP-side di INFRACFG_AO `0x10001380` = `(PA >> 16) & 0xfffff` (64 KiB granularitas, 20 bit), `0x10001388` = `0x1000` (INFRACFG_AO untuk firmware), MPU region 27; `0x1000139c` hanya untuk MD direct path. **XNU memilikinya sejak 2026-12-12** (`mtk_emi=1`: zero 4 MiB, remap `0xff00/0x1000`, MPU region 27 `smc=0` dua kali; §11); window masuk `0xff000000..0xff3fffff`, `BOARD_XNU_MEM_SIZE=0x3f000000` tetap. Detail: `docs/wifi-mt6785.md` | `mt6785.dts`; `platform/mt6785.c`; `platform/include/mt6785.h`; log §11 |
| Wi-Fi | `0x18000000` | `mt6785.dts` `wifi@18000000` |
| BTIF | `0x1100c000` | `mt6785.dts` `btif@1100c000` |
| WMT tahap D (MAND) | **Lolos di HP 2026-12-16** (`mtk_wifi_wmt=1`, epoch `1797388000`): BTIF FIFO polling di `0x1100c000`, WAK pulse sebelum tiap frame MAND dan sebelum stream PDA mentah, PDA MCU patch terunduh (fragmen 1000 B), lalu `WMT_RESET` + `SET_CHIP_ID` (0x6785) + `QUERY_A_DIE` semuanya status OK; power-off vendor + restore penuh (`rgu 0`). Log `logs/wmt-1797388000/` (§11) | `btif_plat.c`/`mtk_btif.c`; `wmt_ic_soc.c`; `hakios.mtk6785_wmt.c`; log pstore §11 |
| WMT tahap E1 (STP full mode) | **Lolos di HP 2026-12-16** (epoch `1797395000`): `QUERY_STP` MAND menjawab `0x11`, `SET_STP` membawa opsi vendor `0x01680EDB` (evt 6 B), host mengganti framing full (`0x80\|seq<<3\|ack`, CRC16-ARC), 10 ms, lalu `QUERY_STP` full dijawab `0x01680EDB`; summary `stp query 0x11, full 0x1680edb: ok`. Log `logs/stp-1797395000/` (§11) | `wmt_ic_soc.c` `_wmt_soc_mode_ctrl`; `stp_core.c` full parser; `hakios.mtk6785_wmt.c`; log pstore §11 |
| PDA addr low-byte flag | Byte rendah field alamat PDA MCU patch (`u4PatchVer`/`u4PatchAddr` offset 24 di header `WMT_PATCH` 28 B) adalah **flag**, bukan alamat — vendor launcher mengosongkannya (`addRess[0]=0`); alamat efektif yang dikirim `cmd[5]=0` → `0x0001c000`. Mengirim verbatim (`0x11`) membuat MCU diam total saat `WMT_RESET` (take 1–2 gagal; take 3 dengan byte dikosongkan lolos) | `wmt_launcher` (jalur `SET_PATCH_INFO`); `wmt_ic_soc.c` `mtk_wcn_soc_pda_patch_dwn`; §11 |
| Tahap E2 (firmware WLAN/HIF) | **Mengunduh firmware sampai `WIFI_START`, start ack belum** (HP 2026-12-18, v8 epoch `1797557741` dan v9 epoch `1797561713`): FUNC_CTRL(WIFI,on) + event pra-download, HIF/PDMA ring TX/RX, HVR/FVR `0x8a00`, 3 DOWNLOAD_CONFIG ack (seq 3/6/8 status 0), dua section EMI (`0x177000`/`0x771a0`, `0x1fe000`/`0x23e90`) mismatch 0, `WIFI_START` seq 0xe (`u4Override=0x2`, `u4Address=0`) terkirim; TX HW ring 3 DIDX `0xe` (14 paket terambil) tetapi RX ring 1 hanya 5 event (EID 2 seq 1/2, EID 1 seq 3/6/8), **tidak ada CMD_RESULT seq 0xe**, `SW_SYNC0` tetap `0x4` selama 10 s poll, `DBGCR01 0xb04` (v9 sekali `0x9ed8` lalu kembali), `int_sta 0x82`, `int_msk 0x20080093`, IRQ `0x1`, mailbox 0. v9 hanya mengubah payload start dari 0 ke `0x2`; hasil sama. Log `logs/wlan8-1797557741/`, `logs/wlan9-1797561713/` (§11). `boot_a` masih berisi image v9, restore stock pending | `fw_dl.c`; `cmm_asic_connac.c`; `hal_pdma.c`; `kal_pdma.c`; `hakios.mtk6785_wlan.{c,h}`; log pstore §11 |
| SPM | `0x10006000` | `mt6785.dts` `sleep` / `spm` |
| CCCI | AP `0x10209000`, MD `0x1020a000`, IRQ 77/174/175 | `mt6785.dts` `ccci_ccif` |
| SCP | `0x10500000` (belum dipakai) | `mt6785.dts` `scp@10500000` |
| Radio (WiFi/BT) | MT6631: firmware `soc1_0_ram_wifi_2a_1_hdr.bin`, `soc1_0_ram_bt_2a_1_hdr.bin`, `soc1_0_patch_mcu_2a_1_hdr.bin`, `WIFI_RAM_CODE_soc1_0_2a_1.bin`, `WMT_SOC.cfg`, `BT_FW.cfg` | vendor tree `proprietary/vendor/firmware/`; `init.wlan_drv.rc`, `init.wmt_drv.rc` |

### 7.9 Boot dan partisi

| Item | Nilai | Sumber |
|---|---|---|
| Boot header | v2 | `BoardConfig.mk` `BOARD_BOOT_HEADER_VERSION := 2` |
| Base | `0x40078000` | `BoardConfig.mk` `BOARD_KERNEL_BASE` |
| Kernel offset | `0x00008000` → PA `0x40080000` | `BoardConfig.mk` `BOARD_KERNEL_OFFSET` |
| Ramdisk offset | `0x07c08000` → PA `0x47C80000` | `BoardConfig.mk` `BOARD_RAMDISK_OFFSET` |
| DTB offset | `0x0bc08000` → PA `0x4BC80000` | `BoardConfig.mk` `BOARD_DTB_OFFSET` |
| Boot image size | `67108864` (64 MB) | `BoardConfig.mk` |
| DTBO size | `8388608` (8 MB) | `BoardConfig.mk` |
| Super size | `9126805504` (8.5 GiB) | `BoardConfig.mk` |
| A/B | ya; `boot`, `dtbo`, `system`, `vendor`, `product`, `vbmeta*` | `BoardConfig.mk`, `fstab.mt6785` |
| `fastboot boot` | **tidak berhasil** (2026-12-06): `Sending ... OKAY` lalu `Booting FAILED (usb_read failed: No such device)`; HP balik ke Android ±25 dtk, pstore tanpa baris loader. Kontrol dengan `boot.img` stock juga wedge di 27.262 KB. Penyebab (LK vs link USB) belum dipisah; tidak ada partisi yang ditulis | uji fisik 2026-12-06, §11 |
| Metadata | `/dev/block/by-name/md_udc` | `fstab.mt6785` |
| Userdata | f2fs, terenkripsi | `fstab.mt6785` |
| xnusys | **ada sejak 2026-12-06** (dibuat dari ujung `userdata`): LBA `12731904..15615991` (2.884.088 blok × 4 KiB = 11,00 GiB), entry GPT 62, `/dev/block/sdc63` (`by-name/xnusys`). Isinya `userland/system.apfs` (2.476.732.416 B) yang dibaca balik dan cocok sha256 `8e6fd9fc…`. `userdata` menyusut jadi LBA `2842624..12731903` (37,72 GiB) dan dibuat ulang oleh `fastboot -w`. Detail di §7.9.4 | diukur & ditulis 2026-12-06, §11 |
| XNU memory window | `0xc0000000` + `0x3fd00000` (range `c0000000-ffcfffff`), di `devices/rosemary/loader.h` | **terukur di HP 2026-12-06**: DT `memory/reg = <0x0 0x40000000 0x0 0x100000000>` (4 GiB); `/proc/iomem` System RAM `c0000000-ffcfffff`; lihat §7.9.1 |
| ramoops/pstore | **terukur & aktif** (2026-12-06): cmdline runtime `mem_address=0x4d010000 mem_size=0xe0000 pmsg_size=0x10000 console_size=0x40000`; `/proc/iomem` memecahnya jadi dump 79×4K, console `0x4d05f000`, bconsole `0x4d09f000`, ftrace 8×0x200, pmsg `0x4d0e0000`. `BOARD_RAMOOPS_CONSOLE=0x4d05f000`, `BOARD_RAMOOPS_PMSG=0x4d0e0000`, ukuran `0x40000`/`0x10000`. Detail + nama file pstore di §7.9.2 | cmdline + `/proc/iomem` (2026-12-06); `fs/pstore/ram.c` + `inode.c` branch `lineage-20` (4.14.326) |
| Marker warm reset | Loader memakai `0x4d09f100` di bconsole, tiga copy berjarak 64 B. Image diagnostik membedakan marker dengan epoch; retensi saat reset dan chain ke Android masih perlu dibuktikan. Vendor 4.14 dapat memakai bconsole | `devices/rosemary/loader.h`; `mtk/loader/run_state.h`; layout §7.9.2 |
| `pram` (panic log) | **tidak ada** di DTB/DTBO stock; `BOARD_PANIC_LOG_SIZE=0` → tanpa node, tanpa memset DRAM | grep `pram` di DTB+DTBO stock = nol hasil |

**Terverifikasi dari `boot.img` stock rosemary** (MIUI 14.0.9.0.TFFTWXM, `images/boot.img` dalam
`rosemary_p_tw_global_images_V14.0.9.0.TFFTWXM_20250114...tgz`, dibaca dengan `unpack_bootimg`):

| Field header v2 | Nilai |
|---|---|
| Page size | **2048** |
| Kernel | load `0x40080000`, size `11899011` |
| Ramdisk | load `0x47c80000`, size `21980136` |
| DTB (tags) | load `0x4bc80000`, size `168893`, address `0x4bc80000` |
| Cmdline | `bootopt=64S3,32N2,64N2 buildvariant=user` |
| OS version | `12.0.0`, patch `2024-12` |
| Boot header size | `1660` |
| Ukuran file | 64 MB (cocok dengan `BOARD_PARTITION_SIZE` boot) |

Jadi **tip 3 sudah terjawab**: base/offset/page size di `BoardConfig.mk` cocok byte-per-byte dengan
image stock. `mtk/tools/chainboot.py` + `build_flashed.py` boleh memakai nilai ini; page size 2048
harus diteruskan ke `mkbootimg`/repack.

**Basis chain untuk RAM boot** (ditarik read-only dari HP, 2026-12-06): `boot_a` Evolution X yang
sedang terpasang — `evolution_rosemary-userdebug 13 TQ3C.230901.001.B1`, 64 MB, sha256
`1ea6e71e…f60bb2ee`, header v2/page 2048, kernel `12.312.485` B di `0x40080000`, ramdisk
`15.440.284` B di `0x47c80000`, DTB `159.169` B di **`0x41f78000`** (bukan `0x4bc80000` seperti
stock), cmdline `bootopt=64S3,32N2,64N2 buildvariant=userdebug`. Kernelnya **gzip + FDT tempelan**
(gzip 12.153.380 B + FDT 159.105 B), ciri khas MTK; `chainboot.py` menangani ini sejak 2026-12-06.
Stock MIUI **tidak** dipakai sebagai basis karena DTB/ramdisk-nya tidak cocok dengan `dtbo` dan
`system`/`vendor` Evolution X yang terpasang.

**Terverifikasi dari DTB stock** (`kernel`+`dtb` dari `boot.img`, di-`dtc`):
- Root: `model = "MT6785"`, `compatible = "mediatek,MT6785"` — **tanpa** nama board. Node rosemary
  (panel, touch, charger, AW87xxx) semuanya datang dari `dtbo.img`, bukan dari DTB di `boot.img`.
- `memory { device_type = "memory"; reg = <0x00 0x40000000 0x00 0x3e605000>; }` → berakhir tepat di
  `0x7e605000`, yaitu `fb_base` LK. Ini batas atas yang dipakai kernel **sebelum** LK menambal ukuran
  DRAM; ukuran RAM sebenarnya belum diketahui.
- `reserved-memory` hanya berisi `ssmr-reserved-cma_memory`, `reserve-memory-sspm_share`,
  `reserve-memory-scp_share`, `ion-carveout-heap`, `consys-reserve-memory`, `wifi-reserve-memory`,
  `reserve-memory-adsp_share`, `soter-shared-mem`. **Tidak ada** `ramoops`, `pstore`, `pram`, atau
  `mtk,mboot` log.
- `chosen` hanya punya `bootargs = "console=tty0 console=ttyS0,921600n1 root=/dev/ram ..."` dan
  `kaslr-seed = <0 0>`; properti `atag,videolfb-*` **tidak** ada di DTB stock.

**Terverifikasi dari DTBO stock** (`images/dtbo.img`, tabel header `0xd7b7ab1e`, 1 entry, 50448 byte):
- Satu-satunya overlay menambal `chosen` dengan:
  ``atag,videolfb-fb_base_l = "~`P"`` (byte `7e 60 50` → `0x7e605000`), `fb_base_h = <0>`,
  `islcmfound = <1>`, `islcm_inited = <0>`, `fps = <0x1770>` (6000), `vramSize = <0x17e8000>`,
  `lcmname = "nt35695_fhd_dsi_cmd_truly_rt5081_drv"`.
  → **sama persis** dengan yang dipakai loader (`BOARD_FB_BASE`, panel 1080×2400).
- Touch di I2C0: `goodix-gtx8@5d` (`goodix,gt9885`; reset GPIO 2, IRQ GPIO 1, 1080×2400, 10 jari)
  **dan** `touch@0` (`focaltech,fts`; reset GPIO 2, IRQ GPIO 1, 1080×2399) — keduanya `status = "okay"`.
  Unit memakai salah satu; harus dicek di unit (lihat §7.4).
- DTBO tidak menambal `reserved-memory` (fragment@7 kosong) → tetap tidak ada zona log/panic.

---

### 7.9.1 Memori terukur di HP (rosemary, 2026-12-06)

Diambil read-only lewat ADB + KernelSU (`adb shell su -c ...`) dari unit fisik `D6K7PZ9HNNT8TCBU`,
Evolution X Android 13, slot `_a`. Tidak ada yang ditulis ke partisi.

| Item | Nilai | Perintah / sumber |
|---|---|---|
| DT `memory/reg` | `<0x0 0x40000000 0x0 0x100000000>` → 4 GiB, `0x40000000`–`0x13fffffff` | `od -An -tx1 /sys/firmware/devicetree/base/memory/reg` |
| `MemTotal` | `3668296` kB (≈3.5 GiB; sisanya dicadangkan firmware) | `cat /proc/meminfo` |
| System RAM (besar) | `c0000000-ffcfffff` = `0x3fd00000` (1021 MiB) | `cat /proc/iomem` |
| System RAM (kedua) | `ffe00000-13fffdfff` | `cat /proc/iomem` |
| Lubang reserved | `ffd00000-ffdfffff` (1 MiB) memisahkan dua range di atas | `cat /proc/iomem` |
| `ro.vendor.mtk_config_max_dram_size` | `0x800000000` (8 GiB, batas konfigurasi chip, **bukan** RAM terpasang) | `getprop` |
| Cmdline runtime | `... androidboot.verifiedbootstate=orange ... androidboot.slot_suffix=_a ... ramoops.mem_address=0x4d010000 ramoops.mem_size=0xe0000 ...` | `cat /proc/cmdline` (root) |

Keputusan window XNU (`devices/rosemary/loader.h`):

- `BOARD_XNU_PHYS_BASE = 0xc0000000`, `BOARD_XNU_MEM_SIZE = 0x3fd00000`.
- Alasannya: itu satu-satunya range System RAM besar yang seluruhnya di atas framebuffer LK
  (`0x7e605000`–`0x7ffffffd`) dan di bawah lubang reserved `0xffd00000`; range kedua
  (`ffe00000-13fffdfff`) terpotong batas 4 GiB sehingga tidak dipakai.
- Konsekuensi: system image `xnusys` yang dibaca loader ke `SYSTEM_PA = XNU_PHYS_BASE + 0x08000000`
  harus cukup kecil (≤ sekitar 890 MiB) agar kernel + ramdisk + system + DTB + boot args muat.
- `ramoops` sekarang dipakai loader dengan alamat terukur; lihat §7.9.2. `BOARD_RAMOOPS_*` di
  `devices/rosemary/loader.h` bukan lagi 0.

### 7.9.2 ramoops/pstore: kernel 4.14 (ROM terpasang), bukan 4.19

Kernel yang berjalan di HP adalah **4.14.332-perf** (Evolution X Android 13). Verifikasi ramoops
memakai branch **`lineage-23.0`** (`Makefile`: 4.14.356) — branch 4.14 yang dipakai proyek ini;
branch `lineage-20` juga 4.14.326 tetapi lebih lama. **Bukan** `lineage-24.0` (4.19.325) yang
dipakai untuk DTS di §7. Layout 4.14 MediaTek berbeda dari 4.19:

- 4.14 `fs/pstore/ram.c`: `dump_mem_sz = size - console_size*2 - ftrace_size - pmsg_size`, lalu
  mendaftarkan **dua** zona console: `console` (cprz) dan `bconsole` (bprz, AEE lockless).
- 4.19 `fs/pstore/ram.c`: hanya satu zona `console`; `dump_mem_sz = size - console_size - ...`.
- Nama file 4.14 `fs/pstore/inode.c`: cprz (id 0) → **`console-ramoops`** (tanpa `-0`), bprz
  (id 2) → `console-ramoops-2`. 4.19 selalu `console-ramoops-0`.
- Header `persistent_ram_buffer` 4.14: `u32 sig; atomic_t start; atomic_t size;` = 12 byte,
  sama dengan `struct ramoops_hdr` loader. Sig di disk `0x43474244` ("DBGC").

Layout terukur (cmdline + `/proc/iomem`, 2026-12-06):

| Zona | Alamat | Ukuran | File pstore (4.14) |
|---|---|---|---|
| dump | `0x4d010000`–`0x4d05efff` | 79 × 4K | `dmesg-ramoops-0` … `-78` |
| console (cprz) | `0x4d05f000`–`0x4d09efff` | `0x40000` | **`console-ramoops`** |
| bconsole (bprz) | `0x4d09f000`–`0x4d0defff` | `0x40000` | `console-ramoops-2` |
| ftrace | `0x4d0df000`–`0x4d0dffff` | 8 × `0x200` | `ftrace-ramoops-0` … |
| pmsg | `0x4d0e0000`–`0x4d0effff` | `0x10000` | `pmsg-ramoops-0` |

Loader memakai **cprz** `0x4d05f000`: itu zona console normal (id 0) yang pertama dibaca pstore.
Default `board.h` `0x4d09f000` adalah bconsole (warisan X6826B); jangan dipakai di rosemary.
`devices/rosemary/loader.h` sekarang mengisi `BOARD_RAMOOPS_CONSOLE=0x4d05f000`,
`BOARD_RAMOOPS_CONSOLE_SIZE=0x40000`, `BOARD_RAMOOPS_PMSG=0x4d0e0000`,
`BOARD_RAMOOPS_PMSG_SIZE=0x10000`.

Catatan: `/sys/fs/pstore` kosong saat boot normal bukan bukti pstore rusak — file hanya dibuat
saat registrasi kalau zona berisi data valid. Loader menulis zona setelah `plog_reset()`, lalu
menyerahkan kendali ke Android tanpa reset, jadi data itu yang dibaca Android saat boot.

### 7.9.3 State unit 2026-12-06: slot A Android, slot B OrangeFox, backup lengkap

Diukur langsung dari unit `D6K7PZ9HNNT8TCBU` (Evolution X Android 13, slot `_a`) setelah HP
tersambung lagi. Bootloader unlocked (`getvar unlocked: yes`, `secure: no`; cmdline
`androidboot.verifiedbootstate=orange`). Properti `ro.boot.verifiedbootstate=green` di Android
adalah spoof ROM, bukan status bootloader; `/proc/cmdline` adalah bukti sebenarnya.

| Item | Nilai | Sumber |
|---|---|---|
| boot_a | Evolution X, sha256 `1ea6e71e…f60bb2ee`, kernel `12.312.485` B, ramdisk `15.440.284` B, DTB `159.169` B, cmdline `bootopt=64S3,32N2,64N2 buildvariant=userdebug` | `dd` + `unpack_bootimg`, 2026-12-06 |
| boot_b | **OrangeFox `recovery.img` byte-identik**, sha256 `20ca6f54…aed8945`, kernel `11.633.017` B, ramdisk `34.203.403` B, cmdline `… androidboot.force_normal_boot=1 twrpfastboot=1 buildvariant=eng` | `dd` + sha256 vs zip `~/Downloads/OrangeFox-R12.1_A12+-Stable-rosemary.zip` |
| active slot | `a` (`fastboot getvar current-slot`), `androidboot.slot_suffix=_a` | getvar/cmdline |
| slot metadata | `slot-count 2`, `slot-retry-count a/b 1`, `slot-successful a/b yes`, `slot-unbootable a/b no` | `fastboot getvar all` |
| `misc` | 512 KiB; BCB `command` di offset 0 dan `slot_suffix` di offset 2048; blok `BCAB` di `0x800`. `set_active b` menulis `_b`, `set_active a` menulis `_a` | dump `dd`, 2026-12-06 |
| set_active | **bekerja**: `set_active b` + reboot → `fox_rosemary` slot `_b`; `set_active a` + reboot → Android slot `_a`. `getvar current-slot` bisa masih `a` tepat setelah `set_active b` (dibaca sebelum reboot); yang menentukan adalah BCB + reboot | uji fisik 2026-12-06 |
| recovery partition | **tidak ada**; `BOARD_USES_RECOVERY_AS_BOOT := true`; OrangeFox ada di `boot_b`, bukan partisi recovery | `BoardConfig.mk`, `fstab.mt6785`, dump partisi |

Backup terverifikasi (sha256 host == device) di `backup/2026-12-06-current/`:
`boot_a.img`, `boot_b.img`, `misc.img` (state `_b`), `misc-a-after-set-active-a.img`,
`misc-b-current.img`, `dtbo_a/b.img`, `vbmeta_a/b.img`, `vbmeta_system_a/b.img`,
`vbmeta_vendor_a/b.img`, `lk_a/b.img` (`lk_a`/`lk_b` identik), `boot_para.img`, `para.img`;
manifest + sha256 di `MANIFEST.txt`. `boot_a.img` identik dengan `backup/boot_a_current.img`
(sha `1ea6…`), `boot_b.img` identik dengan `recovery.img` di zip OrangeFox. Jangan menghapus
`backup/2026-12-06-current/` sebelum ada backup lain yang terverifikasi.

Konsekuensi untuk uji XNU: **tes di `boot_b`** (timpa OrangeFox; Android di `boot_a` tetap utuh)
atau **tes di `boot_a`** (OrangeFox di `boot_b` tetap sebagai recovery; boot image Android harus
dipulihkan dari backup). Jangan menulis `boot_a` dan `boot_b` sekaligus tanpa backup baru.

### 7.9.4 `xnusys` dibuat 2026-12-06 (carve GPT + `fastboot -w`)

Cara yang dipakai: **tulis GPT dulu, baru `fastboot -w`**, supaya f2fs dibuat langsung pada ukuran
baru. (Shrink f2fs *online* dicoba 5× lewat `F2FS_IOC_RESIZE_FS` dan selalu gagal — `EAGAIN`
gc_lock/checkpoint, sekali `EFSCORRUPTED`, tiap kegagalan perlu reboot; lihat `tools/android/f2fs-resize.c`.)

| Langkah | Nilai terukur |
|---|---|
| Disk | `/dev/block/sdc`, 15.620.096 blok × 4096 B = 63.979.913.216 B (59,6 GiB); `userdata` = entry 60 → `sdc61`, `flashinfo` = entry 61 → `sdc62` (16 MiB, berakhir di `last_usable` = 15.620.087) |
| GPT sebelum | `gpt-head.bin`/`gpt-tail.bin` (8 blok masing-masing), sha256 `ed56d21f…`/`1156d374…`, dua salinan sama, dua CRC benar |
| Tabel baru | `tools/userdata-carve.py --wipe --disk sdc DIR 11 xnusys`: `userdata` 2842624..15615991 → **2842624..12731903** (37,72 GiB); `xnusys` **12731904..15615991** (11,002 GiB), entry 62, tipe APFS container. Hanya entry 60 dan 62 yang berubah; blok yang berubah head `lba 1, 3`, tail `lba 15620089, 15620095`; kedua CRC valid |
| Penulisan | dari root shell Android (`su -c`, KernelSU `u:r:ksu:s0`): tiap salinan **tabel dulu, header kedua** (`dd … conv=notrunc,fsync`), lalu dibaca balik → sha256 sama dengan `gpt-head.new` `9575d1a7…` / `gpt-tail.new` `4cbfa654…` |
| `fastboot -w` | `mkfs.f2fs 1.16.0`: `total sectors = 79114240` (37,72 GiB) — jadi LK membaca GPT baru dengan benar; `metadata` di-erase juga |
| `xnusys` | `by-name/xnusys → sdc63`, `blockdev --getsize64` = 11.813.224.448 B |
| Isi | `userland/system.apfs` (2.476.732.416 B) lewat `mtk/tools/system-flash.sh`; baca balik `head -c 2476732416` → sha256 `8e6fd9fc…` sama dengan file |
| Data pengguna | `/data` 38 G (36 G kosong) setelah wipe; aplikasi/foto dipulihkan pengguna dari backup di kartu microSD (`/storage/EEF3-BD96/DataBackup`, 16 GiB, 2026-12-06 23:08) |

Uji boot pertama dengan `ufs_root=1`: §11, run 7 (`logs/xnu-2026-12-06-boot_b-run7-ufsroot.log`).

## 8. Analisis Kualitas Sumber (kenapa bukan MT6833)

### 8.1 Fork MT6833 tidak bisa dipakai sebagai basis driver

Bukti yang ditemukan:

1. `devices/light/boot.log` berakhir dengan panic di userspace:
   `Panicked task ... pid 1: launchd` — jadi klaim “SpringBoard/UI works” di README tidak konsisten dengan
   log boot yang disertakan.
2. `mtk/mt6833/drivers/storage/hakios.mt6833_ufs.c` — fungsi `ufs_read_sectors()` hanya menunggu
   `REG_HCS` idle lalu `return true`; **tidak ada** pembuatan UTP task, UCD, PRDT, doorbell, atau copy data.
   Artinya “UFS read” tidak pernah membaca apa pun.
3. Alamat di driver MT6833 (`0x11270000` UFS, `0x14005000` OVL0, dsb.) tidak cocok dengan DTS MT6785
   (UFS kebetulan sama karena blok MediaTek generik, OVL0 jelas berbeda: `0x14008000`).
4. Beberapa file audio/touch/cellular adalah stub yang mengembalikan sukses tanpa akses hardware nyata.

Kesimpulan: fork itu hanya dipakai untuk **contoh bentuk layer/config/manifest**, bukan isi driver.

### 8.2 Yang benar-benar teruji

- **MT6768 layer** di upstream `mtk/mt6768/` — dipakai di Infinix Hot 20 (`x6826b`), punya driver eMMC,
  keypad, Mali, CONNSYS yang nyata. Struktur dan pola pengambilan register bisa dipercaya.
- **ios-begonia** — SoC sama (MT6785), driver UFS read-only-nya sudah diukur di perangkat (8 KiB pertama
  cocok dengan Linux), touch Novatek, dan probe Mali. Ini referensi terbaik untuk UFS/OVL0/keys MT6785.

---

## 9. Arsitektur Port yang Dipakai

```
mtk/mt6785/                     layer SoC baru (MT6785), dibagi semua HP MT6785
├── soc.conf                    identitas SoC
├── configs/mt6785.config       fragment: driver apa yang dibangun
└── drivers/
    ├── input/                  keypad + MT6359 power key
    └── storage/                UFS read-only (UFSHCI 0x11270000)

devices/rosemary/               layer HP
├── device.conf                 status tiap area (jujur: belum diuji)
├── configs/rosemary_defconfig  common_defconfig + mt6785.config + rosemary.config
└── configs/rosemary.config     CONFIG_DEVICE, FBSCALE, BOOTARGS

devices/manifest.conf           mendaftarkan soc mt6785 dan device rosemary
```

Alasan tidak memakai `devices/rosemary/soc/`: layer SoC dibuat sekali di `mtk/mt6785/` supaya bisa
dipakai HP MT6785 lain (begonia, dll.) dan tidak terduplikasi. `tools/hakios-device.py` sudah mencari
`soc.conf` di `mtk/<soc>/`.

---

## 10. Rencana Kerja Bertahap

| Tahap | Isi | Status |
|---|---|---|
| 0 | Kumpulkan link, DTS, BoardConfig, fstab, analisis sumber | **selesai** |
| 1 | Scaffold `mtk/mt6785/` + `devices/rosemary/`, daftarkan di manifest | **selesai** |
| 2 | Driver tombol MT6785 (keypad + MT6359), read-only | **kode selesai + review vs begonia, belum diuji** |
| 3 | Driver UFS read-only (UFSHCI + GPT + `xnusys`) | **berjalan di HP**: `xnusys` ditemukan di LUN 2 dan volume Darwin dibaca tanpa jalur tulis (§11) |
| 4 | Loader per-device: OVL0 `0x14008000`, framebuffer LK, panel 1080×2400 | **SpringBoard tampil di HP**; smoke audit 2026-12-10 memakai resolusi native 1080×2400 (§11) |
| 5 | `fb_flip` untuk MT6785 di `MiniIOMobileFramebuffer.cpp` | **kode selesai, belum diuji** |
| 6 | Validasi config: `hakios-device.py check rosemary`, `make rosemary_defconfig`, `make config` | **selesai, ketiga perintah lolos (lihat §11)** |
| 7 | Boot XNU dari slot B (image tes), log ke pstore, **tanpa menulis `boot_a`** | **berhasil 2026-12-06**: XNU 22.5.0 boot, root `md0`, userland `hello` jalan sebagai pid 1, log di `console-ramoops`; `fastboot boot` tetap tidak dipakai (LK menolak). Fallback otomatis ke slot a setelah percobaan gagal |
| 8 | Touch FT5452 (FocalTech `0x38`) di I2C0 | **sampling 1 ms: 10/10 swipe pendek masuk, tap Settings langsung**; scroll dan swipe tepat setelah pindah aplikasi masih lambat, penyebab (touch vs render) sedang diukur (§11) |
| 9 | Audio AW87xxx / AFE | belum |
| 10 | CONNSYS Wi-Fi/BT, CCCI modem, battery | **probe AP CONNSYS + siklus AP terisolasi lolos di HP 2026-12-11** (proteksi 13\|14\|18 + 10 di-SET/ACK, dua bank power ACK, kembali dingin + terisolasi); **power-on urutan vendor dari XNU lolos 2026-12-12** (`mtk_wifi_power=1`, `IP_VER 0x10020600` cocok, power-off + restore penuh, tahap B); **EMI window + MPU region 27 dari XNU lolos 2026-12-12** (`mtk_emi=1`, `smc=0` dua kali, window `0xff000000` milik XNU, tahap A); **tahap D MAND lolos 2026-12-16** (`mtk_wifi_wmt=1`: PDA MCU patch + reset + SET_CHIP_ID + QUERY_A_DIE OK di `logs/wmt-1797388000/`, §11); **tahap E1 full-mode switch lolos 2026-12-16** (`QUERY_STP 0x11` → `SET_STP 0x01680EDB` → `QUERY_STP` full `0x01680edb`, `logs/stp-1797395000/`, §11); **tahap E2 v8/v9 lolos sampai `WIFI_START`** (2026-12-18: FUNC_CTRL(WIFI,on), HIF/PDMA, ACCESS_REG HVR/FVR `0x8a00`, 3 config ack, 2 section EMI mismatch 0, 14 paket TX terambil; tetapi CMD_RESULT start tidak datang dan `SW_SYNC0` tetap `0x4`, `logs/wlan8-1797557741/` dan `logs/wlan9-1797561713/`, §11); kehadiran baterai dan status charger terbaca; radio, modem, dan pelaporan level baterai belum |
| 11 | UFS root (`ufs_root=1`) setelah `xnusys` dibuat dan driver terbukti membaca | **berhasil 2026-12-06** (run 7): driver UFS menemukan `xnusys`, `BSD root: ufs0`, APFS volume "System" dari flash ter-mount (45.044 file, 601.946 blok), stage0 → init (`36 checks, 1 failed`), `/redwood/etc/rc` → `/sbin/launchd.darwin` mulai lalu panic `Library not loaded: /usr/lib/libSystem.B.dylib` (dyld shared cache belum ada — jalur `flashboot.apfs`/cryptex, §11) |
| 12 | Mali-G76 (opt-in) | **step 6/6, GLES/Panfrost zero-copy, parent 3 pada smoke audit**; belum ada pacing interaksi (§11) |

---

## 11. Progress Log

### 2026-12-18 (Wi-Fi tahap E2 v8 & v9 di HP: firmware sampai `WIFI_START`, start ack tetap hilang; restore pending)

- **v8 di-flash ke `boot_a` dan dijalankan di HP** (`logs/wlan8-1797557741/`: `console-ramoops`
  261.264 B sha `df11547d…fabda`, `pmsg-ramoops-0` 12.801 B sha `23032578…17962`; image
  `output/rosemary-wlan8-1797557741/xnu-flashed-slot_a.img` 39.340.032 B sha `6fabaefd…a675`,
  epoch `1797557741`, kernel 14.915.448 B sha `4e213902…0e09`, CFW2 count 5). Urutan yang
  tercatat: stage A/D/E1 lolos; `func ctrl sent/evt 0 0x5`; `hif sys rev 0 0`; `hif irq ena
  0x1`; `lpctl before 0x30001` → `driver own 0x1 0x30000`; `dmashdl init 0x180001 0x600000`;
  `glo cfg off 0x10001870` → `glo cfg on 0x54001875` → `fwdl bypass on 0x54001a75`; TX ring
  base `0xcaa72000` (HW0), `0xcaa73000` (HW15), `0xcaa74000` (HW3); `sync after rings 0x2`;
  `ready pre 0x2`; ACCESS_REG HVR `0x80021000` → reply EID 2 `0x8a00`, FVR `0x80021004` →
  `0x8a00` (`rx evt 0x201/0x202`); 3 section config ack seq 3/6/8 status 0 (`rx evt 0x103/0x106/
  0x108`); section 3/4 EMI `0x177000`/`0x771a0` dan `0x1fe000`/`0x23e90` mismatch 0;
  `wifi start 0x48 0xe`; **`start ack 0xe 0xffffffff` setelah ~2,4 s**; `sync after start ack
  0x4`; `fwdl bypass off 0x54001875`; poll pasca-start 700 iterasi (~10 s): `sync0 0x4`,
  `dbgcr 0xb04`, `irq 0x1`, `mailbox 0`, `rx didx r0/r1 0/0x5`, `lpctl 0x30000`, `txdidx HW3
  0xe`; diagnostik akhir: `int_sta 0x82`, `int_msk 0x20080093`, `tx didx 0/3 = 0/0xe`, `rx1
  didx 0x5`, `rx0 cidx 0xff`, `top_hcr/strap 0xffffffff`, `lpctl/status 0x30000 0x600000`,
  `grp0/gp0 0xfff0003 0x100000`, `glo end 0x54001875`; 14 paket TX terambil (TX HW ring 3 DIDX
  = `0xe`), RX ring 1 hanya 5 event (EID 2 seq 1/2, EID 1 seq 3/6/8) — **tidak ada CMD_RESULT
  seq 0xe untuk `WIFI_START`**. Power-off vendor + restore penuh OK.
- **v9 (perubahan payload `WIFI_START`, diuji di HP)**: satu delta dari v8 — payload 8 B
  `u4Override` diisi `0x2` (`START_DELAY_CALIBRATION` BIT(1), karena `fgIsSupportDelayCal=TRUE`
  untuk semua chip non-6632) dan `u4Address=0` (tanpa `START_OVERRIDE_START_ADDRESS` karena
  `ram_entry=0`, tanpa `START_WORKING_PDA_OPTION` karena `PDA_N9`), sesuai
  `wlanConfigWifiFunc()` gen4m. `tools/mt6785-test/wlan_test.c` sekarang menangkap
  `start_payload[8]` dan mengassert `ld32(+0)==0x2`, `ld32(+4)==0`; `sh tools/mt6785-test/run.sh`
  lulus. Kernel `hakios-kernel` 14.915.456 B sha
  `2bb35557ca5bbf18ecd7c147b3d1cb9acbab64116b242bc4f3c3c03f0a6fb161`. Image
  `output/rosemary-wlan9-1797561713/xnu-flashed-slot_a.img` 39.340.032 B sha
  `ef2ccbcf4ec2dd950dd3757aaad1d7a419ce04b85403f2e11f2fe0bec58b0198`; loader 47.408 B sha
  `3205032f160f254faf3ad4974d2713a7303b1b93263f1ee3c171067f01c6e8b5`; payload 24.963.120 B
  sha `bf72227a30d551b7ed2e8e4e4ef9345f629418527bce44cdd9abebf3e69e0b7d`; firmware sum
  1.563.227 B (5 entri `mcu`/`bt`/`wifi`/`mcupatch`/`wlanram`); epoch `1797561713`; boot args
  `… mtk_emi=1 mtk_wifi_rompatch=1 mtk_wifi_wmt=1 mtk_wifi_wlan=1 …` (versi lengkap di
  `output/rosemary-wlan9-1797561713/build.sh`). Di-flash ke `boot_a` lewat `fastboot flash
  boot_a`, reboot; HP kembali ke Android A (dikonfirmasi pengguna).
- **Hasil v9 di HP** (`logs/wlan9-1797561713/`: `console-ramoops` 261.264 B sha
  `afc0c215f33beceae3639d341c74889e1bfb5dd86e04a7d57e5234db94c20b50`, `pmsg-ramoops-0` 12.284 B
  sha `b5dc4888d05914f240d36927b85424f475a4c25b86032100d9a04842595db17f`): **identik dengan v8,
  payload `u4Override=0x2` tidak mengubah apa pun**. Baris kunci: `wifi start 0x48 0xe` di
  `[181193327]`, `start ack 0xe 0xffffffff` di `[183592395]` (~2,4 s), `sync after start ack
  0x4`, `fwdl bypass off 0x54001875`; poll 700 iterasi sampai `[193962699]` dengan `sync0 0x4`,
  `dbgcr 0xb04` **kecuali satu sampel `0x9ed8` di `[188792496]`** (~7,6 s setelah start) lalu
  kembali `0xb04`; `irq 0x1`, `mailbox 0`, `int_sta 0x82`, `int_msk 0x20080093`, `tx didx 0/3
  = 0/0xe`, `tx didx 15/rx0 = 0/0`, `rx1 didx 0x5`, `rx cidx 0xff`, `rx0 desc0
  0xcaa7e000/0x9300000`, `rx1 desc0 0xcab11000/0xf000000`, `lpctl/status 0x30000 0x600000`,
  `grp0/gp0 0xfff0003 0x100000`, `glo end 0x54001875`; TX ring 3 DIDX `0xe` = 14 paket terambil;
  RX ring 1 hanya 5 event (`rx evt 0x201 0`, `0x202 0x4`, `0x103/0x106/0x108 0`); tidak ada
  CMD_RESULT seq 0xe; `func ctrl evt 0 0` kedua setelah poll (EID/FUNC status). Power-off vendor
  + restore penuh OK (`vendor off done: spm 0xd66bdd 0xd020dd`, `restored: ctrl, rgu 0x12 0`).
- **Catatan diagnostik**: baris ringkasan `wlan: sections … rxev …` di `hakios.mtk6785_connsys.c`
  terpotong di `rxev` pada buffer console (field setelahnya — `cfgack`, `startack`, `lastevt`,
  `int_sta`, `dbgcr`, … — tidak tercetak di baris ringkasan); nilai-nilainya ada di baris `say()`
  terpisah di atas, tetapi run berikutnya sebaiknya memperpendek/memecah ringkasan itu agar
  terbaca utuh. Catatan lain: `top_hcr/strap` selalu `0xffffffff`; `ready_pre` `0x2` (hanya
  N9_DONE, sebelum download); `SW_SYNC0` bit INIT_DONE (`0x2`) tidak pernah muncul.
- **Hipotesis yang belum terbukti** (perlu audit lanjutan, bukan kesimpulan): (a) apakah vendor
  menunggu/mengurus resource TX (TC0/TC4, `nicTxAcquireResource`, PLE/PSE page) untuk init cmd;
  (b) apakah `wlanDownloadSection`/chunk CID 0 atau `WIFI_START` butuh TX header/field atau
  timing/quit berbeda (mis. jeda antar chunk, `DMADONE`/writeback, `HAL_ENABLE_FWDL(FALSE)`
  lebih awal/akhir); (c) apakah firmware sebenarnya assert/mati (`DBGCR01 0x9ed8` sesaat bisa
  petunjuk state/PC) vs hanya event yang tak terbaca (port/ring RX, `nicRxWaitResponse` forced
  port 1, CIDX release); (d) apakah `SW_SYNC0` perlu register/page berbeda atau firmware memang
  tidak pernah sampai `WIFI_START`. Semua belum dibuktikan.
- **State HP 2026-12-18 (akhir sesi)**: Android A sehat (`_a`, `sys.boot_completed=1`, KernelSU
  `u:r:ksu:s0`). **`boot_a` masih berisi image v9 XNU** yang chain-boot ke Android: 39.340.032 B
  pertama sha `ef2ccbcf…0198`, sha seluruh partisi 64 MB
  `4563bb72ebeb80d0f94c012a9f49a0a45f707a791537fd29c8508b7fdf89a65b`; BCB `misc` 32 byte pertama
  nol (sha `66687aad…`). Restore stock `backup/2026-12-06-current/boot_a.img`
  (`1ea6e71e…f60bb2ee`) **pending** dan butuh fastboot lewat **Power+Volume Down** (jangan
  `adb reboot bootloader`). Semua perubahan v8/v9 belum di-commit.

### 2026-12-18 (Wi-Fi tahap E2 v7 di HP + v8 siap: ack start hilang, sinkron ring/offset diperbaiki)

- **v7 di HP** (`logs/wlan7-1797422880/`: `console-ramoops` sha `3a2f5ad8…67c3`, `pmsg-ramoops-0`
  sha `ced3b440…9416`): stage A/D/E1 lolos; `func ctrl evt 0 0x5` pra-download; `hif sys rev 0 0`;
  `hif irq ena 0x1`; `lpctl 0x30001`→`0x30000`; `dmashdl init`; `glo 0x10001a70`→`0x54001a75`;
  `sync after rings 0x2`; 3 cfg ack seq 1/4/6 status 0; EMI `0x177000`/`0x771a0` dan
  `0x1fe000`/`0x23e90` mismatch 0; `wifi start 0x48 0xc`; `start ack 0xc 0xffffffff` (~2,37 s);
  retry seq `0xd` juga `0xffffffff`; poll 700 iter `sync 0x4`, `rx didx r0/r1 0/0x3`, `txdidx 0xd`;
  `rx1 desc0 0xcaafd000/0x401c0000`, `rx0 desc0 0xcaa7d000/0x8000000`; `wcir 0x42424242` (page
  0x18000000 bukan MCR WCIR); ringkasan `packets 13 rxev 3 cfgack 0 startack 0xffffffff lastevt
  eid 1 seq 6`. **Tidak ada CMD_RESULT untuk WIFI_START dan `SW_SYNC0` tidak pernah `0x6`.**
- **Akar masalah v7 vs vendor** (gen4m): (1) `WPDMA_PAUSE_TX_Q` = HIF+`0x0224`, `MCU2HOST_SW_INT_ENA`
  = HIF+`0x01F4`, `WPDMA_PAUSE_RX_Q_TH10/TH32` = HIF+`0x0260/0x0264` ditulis di `asicPdmaConfig`
  (v7 menulis `0x4218/0x4220`, jadi pause-TX dan error-detect tidak pernah kena); (2) `HAL_ENABLE_FWDL`
  (GLO bit9) aktif setelah ring+dummy dan mati tepat setelah download kembali, bukan di
  `pdma_config`; (3) `wlanSetChipEcoInfo` (ACCESS_REG CID 3 TOP_HVR `0x80021000`/TOP_FVR
  `0x80021004`, balasan EID 2 addr@+24 data@+28 di RX ring 1) belum pernah dikirim; (4) TX ring 0
  (SW0→HW0) tidak diinisialisasi, TXD awal harus `DMADONE=1`; (5) RX ring0 256×2352, ring1
  16×3840 (v7 256×2048), init order base/CIDX/CNT/ext dengan ext pakai SW index; (6) `rx_drain`
  harus mengikuti `kalDevPortRead`: baca CIDX tiap pass, hitung `halWpdmaGetRxDmaDoneCnt` dari
  CIDX+DIDX, poll `DMADONE`, skip `LastSec0==0`/`SDLen0 > buf` (tetap restore + maju CIDX),
  restore `SDPtr0/SDPtr1/SDLen0`; (7) vendor tidak retry WIFI_START.
- **v8 (kode selesai, host suite lulus, image siap, belum di HP)**: header `hakios.mtk6785_wlan.h`
  + `hakios.mtk6785_wlan.c` diperbarui dengan semua poin di atas; 5 halaman descriptor DMA
  (`0x5000`) + 4 pkt page + pool RX 256×2352 dan 16×3840 (`DMA_SIZE` 0x10B000-an, layout baru di
  `hakios.mtk6785_connsys.c`); ACCESS_REG HVR lalu FVR (hanya bila HVR sukses); `ready_pre`
  `SW_SYNC0` pra-download; tanpa retry; `fwdl_bypass` on/off di posisi vendor; diagnostik
  `TOP_HCR`/`STRAP_STA`/`DBGCR01`/`WF_MAILBOX_DBG`/`IRQ_STAT`/`MCU2HOST_SW_INT_STA`/`WPDMA_INT_STA`
  (clear tulis balik)/TX DIDX 0,3,15/RX DIDX/CIDX; `tools/mt6785-test/wlan_test.c` fake v8 (CIDX
  read, DIDX next-free, `LastSec0`, restore, ring0, offsets baru, ACCESS_REG) — `sh
  tools/mt6785-test/run.sh` lulus. Kernel `hakios-kernel` 14.915.448 B sha
  `4e213902…0e09` (exit 2 = symbol-set check bawaan).
- **Image v8**: `output/rosemary-wlan8-1797557741/xnu-flashed-slot_a.img` 39.340.032 B sha
  `6fabaefd…a675`, epoch `1797557741`, loader 47.424 B sha `ccd48310…d4ab`, payload 24.963.024 B
  sha `29a7340e…99d0`, CFW2 count 5, boot-arg `mtk_emi=1 mtk_wifi_rompatch=1 mtk_wifi_wmt=1
  mtk_wifi_wlan=1`. **Sudah dijalankan di HP** (lihat entri teratas 2026-12-18).
- **State HP 2026-12-18**: adb `D6K7PZ9HNNT8TCBU` terdeteksi, Android A sehat (`_a`,
  `sys.boot_completed=1`, KernelSU `u:r:ksu:s0`); `boot_a` masih berisi image v7 XNU
  (`232b5fd6…6585de`) yang chain-boot ke Android; restore stock `backup/2026-12-06-current/boot_a.img`
  (`1ea6e71e…f60bb2ee`) dan flash v8 menunggu fastboot (Power+Volume Down).

### 2026-12-16 (Wi-Fi tahap E2 v6/v7: firmware WLAN terunduh sampai `WIFI_START`, ack belum terbaca; v7 siap diuji)

- **v6 di HP** (`output/rosemary-wlan-1797394408/`, image 39.337.984 B sha `c816e065…b48962`, log
  `logs/wlan-1797394408/`: console sha `cc5e3794…784cb`, pmsg `9f251774…c381`): stage A stale-take/
  remap/MPU 27, `lpctl 0x30001`→`0x30000`, `dmashdl init`, `glo 0x10001a70`→`0x54001a75`, ring 3/15
  base `0xcaa74000`/`0xcaa75000`, 3 cfg ack (seq 1/4/6 status 0), EMI `0x177000`/`0x771a0` dan
  `0x1fe000`/`0x23e90`, `wifi start 0x48`, `start ack 0xc 0xffffffff` (~2,37 s), `rx didx r0/r1 0/0x3`,
  `rx1 desc0 0xcaafc000/0x401c0000`, ring cidx/didx 12/12, summary `packets 12 sync0 0x4`. Ack
  start tidak pernah dibaca karena drain RX berhenti saat wait ack selesai, lalu poll `SW_SYNC0`
  tanpa menyentuh ring; event FUNC_CTRL (`0 0x5`) baru dibaca ~2,4 s kemudian. `SW_SYNC0 0x4` =
  N9_DONE saja, INIT_DONE (bit 1) belum.
- **Audit vendor**: delta v6 vs `fw_dl.c`/`cmm_asic_connac.c` = `CONN_HIF_ON_IRQ_ENA` BIT(0)
  (`0x7008`, chip offset → AP `0x18007008`), `HAL_ENABLE_FWDL(FALSE)` clear `GLO_CFG` bit 9, wait
  event FUNC_CTRL sebelum download, drain RX saat poll pasca-start.
- **v7 (kode selesai, host suite lulus, sudah di HP 2026-12-16, gagal: start ack 0xffffffff)**: wait FUNC_CTRL event pra-download (budget
  ~15 s wall, probe LSR DR non-blocking), tulis `0x7008` BIT(0), `rx_drain` menangkap CMD_RESULT
  seq yang dicari, retry WIFI_START sekali bila ack hilang dan ready belum penuh, poll pasca-start
  terpadu ~10 s (drain RX 1/0, baca `SW_SYNC0`+`WCIR 0x18000000`, log time-series tiap 32 iter,
  early exit saat `0x6`), clear `GLO_CFG` bit 9 setelah poll, readback EMI (`mismatch`), ringkasan
  `glo %#x->%#x->%#x wcir %#x startack %#x`. `sh tools/mt6785-test/run.sh` lulus (termasuk fake run
  `sync0 0x6`, start ack 0). Kernel `hakios-kernel` 14.915.360 B sha `c0a4f542…d39b59`.
- **Image v7**: `output/rosemary-wlan7-1797422880/xnu-flashed-slot_a.img` 39.340.032 B sha
  `232b5fd6…6585de`, epoch `1797422880`, loader 47.408 B sha `35c679cb…715b4`, payload 24.963.024 B
  sha `8dee0723…22f56`, CFW2 count 5. **Sudah dijalankan di HP** (lihat entri 2026-12-18): `boot_a`
  masih berisi image ini (chain-boot ke Android) sampai restore/flash berikutnya.
- **State HP**: adb `D6K7PZ9HNNT8TCBU` tidak terdeteksi saat entri ini ditulis; `boot_a` masih berisi
  image v6 XNU (chain-boot Android), restore stock `backup/2026-12-06-current/boot_a.img` pending.

### 2026-12-16 (Wi-Fi tahap E1 BERHASIL: STP pindah ke full mode, MCU menjawab `0x01680EDB`)

- **Tujuan**: membuktikan `_wmt_soc_mode_ctrl(MTKSTP_BTIF_FULL_MODE)` dari XNU setelah tahap D
  (`wmt_ic_soc.c:1136`): `QUERY_STP` di MAND (opsi default `0x11`) → `SET_STP` dengan kata opsi
  vendor `0x01680EDB` → host mengganti framing → 10 ms → `QUERY_STP` full mode harus menjawab
  opsi yang sama. Vendor membatalkan proses bila ada byte/panjang yang tidak cocok
  (`wmt_core_init_script_retry` menuntut `u4Res == evtSz` lalu `memcmp`).
- **Kode**: `hakios.mtk6785_wmt.c` menambah `stp_send_ack`, `stp_read_frame`,
  `stp_read_until_data`, `wmt_command_full` (framing `0x80|seq<<3|ack`, `type<<4|len>>8`, len, sum,
  payload, CRC16-ARC LE; ACK-only tepat 4 byte tanpa CRC; `txseq` naik tiap perintah) dan blok E1
  setelah A-die. Hasil E1 disimpan di `report->stp_status` (`0xffffffff` = tidak pernah jalan)
  supaya kegagalan E1 tidak menutupi bukti tahap D; `mtk6785_wmt_run()` tetap mengembalikan status
  tahap D. `hakios.mtk6785_connsys.c` mencetak `wmt: stp query %#x, full %#x: %s`.
- **Tes host**: `tools/mt6785-test/wmt_test.c` menambah emulator full mode (ACK-only lalu frame data,
  memeriksa header sum/CRC/seq/ack dan menjawab dengan ACK + evt full `0x01680EDB`), vektor
  CRC-16/ARC `"123456789" == 0xBB3D`, bentuk frame penuh (`{0,7,0}` → b0 `0x87`), dan asersi
  `stp_query == 0x11`, `stp_full == 0x01680EDB`, `stp_status == OK`, `!bad_full`, `saw_host_ack`;
  run yang stall menuntut `stp_status == 0xffffffff`. `sh tools/mt6785-test/run.sh` lulus penuh.
- **Image**: `output/rosemary-stp-1797395000/xnu-flashed-slot_a.img` 38.682.624 B sha
  `9c760350…117f3`; kernel 14.897.872 B sha `1641a50b…aa0a`; loader 47.360 B sha `8fb65e10…d507`
  (epoch `1797395000`, `mtk_wifi_rompatch=1 mtk_wifi_wmt=1`, tanpa `mtk_wifi_power`/
  `mtk_connsys_ap_cycle`); payload 24.945.536 B sha `e7e1de5c…79ca`; CFW2 count 4.
- **Hasil di HP** (`logs/stp-1797395000/`: `console-ramoops` 261.264 B sha `13dbd5c0…253f`,
  `pmsg-ramoops-0` 12.882 B sha `f8f2baab…a577`), verbatim:
  `wmt: pda cfg 0 0x5`; `wmt: pda body sent 0x5740 0x1c011`; `wmt: pda rx 0 0`;
  `wmt: reset 0 0x5`; `wmt: set chip id 0 0x5`; `wmt: query a-die 0 0x66318b01`;
  **`wmt: stp query 0 0xa`**; **`wmt: stp set 0 0x6`**; **`wmt: stp full 0 0xa`**; summary
  **`wmt: stp query 0x11, full 0x1680edb: ok`**. Artinya MCU menerima `SET_STP` dan menjawab
  `QUERY_STP` dengan opsi full-mode `0x01680EDB` — framing full mode host↔MCU terbukti di HP.
- **Run sehat**: power-off vendor + restore penuh (`vendor off done: spm 0xd66bdd 0xd020dd`,
  `restored: ctrl, rgu 0x12 0`), tanpa panic; Mali 900 MHz/875 mV lewat MFGPLL; touch epoch sama;
  XNU boot ke SpringBoard (332 baris); watcher 140 s menyimpan snapshot lalu Android A kembali
  sendiri.
- **Pemulihan**: `boot_a` diflash balik dari `backup/2026-12-06-current/boot_a.img` lewat fastboot
  (Power+Volume Down), baca-balik dari Android sha `1ea6e71e…f60bb2ee`, slot `_a`,
  `sys.boot_completed=1`, root `u:r:ksu:s0`, BCB `misc` 32 byte nol.
- **Berikutnya (tahap E2)**: `FUNC_CTRL(WIFI,on)` (`{01 06 02 00 03 01}`, tipe `WMTDRV_TYPE_WIFI=3`,
  evt `{02 06 01 00 status}`) lalu unduh firmware WLAN (`WIFI_RAM_CODE_soc1_0_2a_1.bin`, 636.700 B
  milik HP) lewat HIF/PDMA di `0x18000000` — bukan jalur WMT; pinmux/CCIF/BTIF-DMA belum terbukti.

### 2026-12-16 (Wi-Fi tahap D BERHASIL: PDA + reset + SET_CHIP_ID + QUERY_A_DIE di MAND)

- **Tujuan**: membuktikan jalur BTIF (`0x1100c000`) + WMT/STP-MAND dari XNU (`mtk_wifi_wmt=1`)
  setelah tahap A/B/C: unduh PDA MCU patch (`mcupatch.bin` milik HP, file 22.366 B, body `0x5740`),
  lalu `WMT_RESET` → `SET_CHIP_ID` (0x6785) → `QUERY_A_DIE`, semuanya di MAND (tanpa full-mode switch).
- **Take 1** (epoch `1797173000`): PDA cfg OK, body terkirim, `WMT_RESET` timeout di budget ~500 ms.
- **Take 2** (epoch `1797177000`, image `f743384b…`; log `logs/wmt-1797177000/`: console sha
  `8724637d…`, pmsg `aabbe8c3…`): timeout byte-pertama reset diperpanjang ke 20000×100 µs (2 s,
  vendor `WMT_LIB_RX_TIMEOUT` `wmt_lib.h:72`, plus drain RX sebelum tiap TX ala `wmt_ctrl_tx_ex`
  dan fragmen PDA 1000 B ala `DEFAULT_PATCH_FRAG_SIZE` `wmt_ic_soc.c:53`) — tetap timeout setelah
  ~2,4 s riil; `pda rx 0/0`, `reset lsr 0x60` (THRE|TEMT, tanpa DR), `reset rx head 0` → MCU diam
  total, hipotesis timeout **ditolak**.
- **Akar penyebab**: byte rendah field alamat PDA di header `WMT_PATCH` 28 B (LE u32 offset 24,
  file `0x0001c011`) adalah **flag**, bukan alamat — vendor launcher mengosongkannya
  (`addRess[0]=0` di jalur `SET_PATCH_INFO`). Driver mengirim verbatim (`0x11`) pada take 1–2.
  Perbaikan: PDA cfg `cmd[5]=0` → alamat efektif `0x0001c000`; tes host `wmt_test.c` kini
  mengassert cfg address `0x0001c000`; `sh tools/mt6785-test/run.sh` lulus penuh.
- **Take 3 (BERHASIL)** epoch `1797388000`, image `output/rosemary-wmt-1797388000/xnu-flashed-slot_a.img`
  38.680.576 B sha `555e985e…93f5` (CFW2 count 4), kernel 14.897.312 B sha `0aabc969…`. Log
  `logs/wmt-1797388000/`: `console-ramoops` 261.264 B sha `f886e660…`, `pmsg-ramoops-0` 11.353 B
  sha `9720f349…`. Baris kunci: `wmt: pda cfg 0 0x5`; `wmt: pda body sent 0x5740 0x1c011`;
  `wmt: pda rx 0 0`; **`wmt: reset 0 0x5`**; **`wmt: set chip id 0 0x5`**;
  **`wmt: query a-die 0 0x66318b01`**; summary `tx 22412 B … pda rx 0/0, adie 0x66318b01: ok`;
  power-off vendor + restore penuh (`rgu 0`), tanpa panic. Parse adie masih generik (frame MAND
  ≥9 B → `adie = LE32(payload[5..8])`); yang terbukti adalah status OK — layout field persis
  belum terkonfirmasi (template EVT vendor hanya 5 B dan MT6785 tanpa `OPT_QUERY_ADIE`).
- **Run sehat**: MCU idle `0x1d1e` tahap C; XNU boot ke SpringBoard; watcher timeout, Android A
  kembali sendiri. Flash-readback take 3 sha-identik; BCB `misc` 32 byte nol.
- **Pemulihan**: `boot_a` diflash balik dari `backup/2026-12-06-current/boot_a.img` lewat fastboot
  (Power+Volume Down), baca-balik sha `1ea6e71e…`, slot `_a`, `sys.boot_completed=1`, root
  `u:r:ksu:s0`, BCB `misc` 32 byte nol.
- **Berikutnya**: tahap E — full-mode switch (`init_table_1_2/4/5` + tunggu 10 ms), lalu
  `FUNC_CTRL(WIFI,on)`, lalu unduh `WIFI_RAM_CODE_soc1_0_2a_1.bin` (636.700 B, blob HP) ke window
  EMI lewat HIF/PDMA; kebutuhan pinmux/CCIF/BTIF-DMA masih **belum terbukti**. Settings iOS kini
  menampilkan Wi-Fi "Not Connected" (stub UI, belum ada driver di baliknya).

### 2026-12-13 (Wi-Fi tahap C BERHASIL: tiga ROM patch dari XNU, MCU idle `0x1d1e`)

- **Tujuan**: menyalin `soc1_0_ram_{mcu,bt,wifi}_2a_1_hdr.bin` milik HP (bukan ref lineage-23.0) ke
  EMI `0xff000000` dari XNU sebelum reset MCU dilepas, lalu melepas reset dan menunggu idle.
- **Jalur firmware baru**: tiga file tidak lagi masuk ke blob kernel (image MCU epoch `1797161045`
  tidak pernah menulis pstore). `mtk/tools/chainboot.py --fw mcu=… --fw bt=… --fw wifi=…` menaruh
  tabel `CFW2` page-aligned setelah dtb section dan menaikkan `dtb_size` (header v2 offset 1648);
  LK membaca `g_bimg_sz` byte ke `SCRATCH_ADDR 0x4E000000` (`target/k85v1_64/rules.mk`) dan hanya
  menyalin `fdt_totalsize` ke `tags_addr` (`boot_info.c:196`). Loader `firmware_from_bootimg()`
  memindai tabel itu dan mengisi `pi.firmware[]`; entri payload XNUP tetap menang.
- **Panic take 2** (epoch `1797170000`, foto pengguna): `ml_io_map(0xff000000, 0x400000)` di stage C
  gagal `kmem_alloc … ENOMEM` karena stage A sudah memetakan 4 MiB yang sama dan `io_map.c`
  `IO_MAP_SIZE` hanya 8 MiB. Perbaikan: `hakios_mtk6785_emi_window` menyimpan VA mapping stage A;
  stage C memakainya, tidak memetakan ulang.
- **Take 3 (BERHASIL)** epoch `1797170000`, image 38.656.000 B sha `80ba16dd…`, kernel 14.896.528 B
  sha `9952d4cd…`, loader 47.280 B sha `933cf5f5…`; payload 24.944.192 B (kernel + system + ramdisk,
  tanpa firmware). Log `logs/rompatch3-1797170000/`: `console-ramoops` 261.264 B sha `ce91a655…`,
  `pmsg-ramoops-0` 12.960 B sha `fd0b75c9…`. Baris kunci:
  `rompatch test, vendor order, before: … table 0xc8400000, count 3`;
  `rompatch mcu: file 122904 B, body 0x1dfe8 at EMI+0 … ok`;
  `rompatch bt: file 571025 B, body 0x8b661 at EMI+0x80000 … ok`;
  `rompatch wifi: file 197756 B, body 0x3044c at EMI+0x140000 … ok`;
  `IP_VER 0x10020600 HW 0x8a00 FW 0x8a00 CONF 0x2 CPUPCR 0xb04: ok`;
  **`MCU alive 0x1d1e (want 0x1d1e), +0x16c 0x10241400`**;
  `vendor off done`; `restored: ctrl, rgu 0x12 0`; `rompatch test done: … rgu 0`.
- **Run sehat**: EMI stage A `0 words were not zero` (sudah di-zero run sebelumnya), MPU region 27
  `smc=0` dua kali; Mali 900 MHz/875 mV dua job `0xc0ffee01`; touch epoch `1797170000` 0 error I²C;
  XNU boot ke SpringBoard; watcher 140 s reset, Android A kembali sendiri.
- **Pemulihan**: `boot_a` diflash balik dari `backup/2026-12-06-current/boot_a.img` lewat fastboot
  (Power+Volume Down), baca-balik sha `1ea6e71e…`, slot `_a`, `sys.boot_completed=1`, root
  `u:r:ksu:s0`, BCB `misc` 32 byte pertama nol.
- **Berikutnya**: tahap D (BTIF `0x1100c000` + WMT/STP ke MCU yang kini bisa idle) dan E (firmware
  WLAN ke window yang sama). Stage C mematikan CONNSYS lagi setelah tes; D/E harus membuka jalan
  komunikasi ke MCU sebelum power-off.

### 2026-12-12 (Wi-Fi tahap A: XNU mengambil window EMI + MPU region 27 — `smc=0` dua kali)

- **Tujuan**: membuktikan driver baru `mtk/mt6785/drivers/wifi/hakios.mtk6785_emi.c` +
  `drivers/core/hakios.mtk6785_emi.h` mengambil window CONNSYS 4 MiB di `0xff000000` dari sisi
  XNU (`mtk_emi=1`): zero 4 MiB, tulis remap INFRACFG_AO `0x380 = (PA>>16)` dan `0x388 = 0x1000`,
  lalu SET MPU region 27 lewat TF-A (`MTK_SIP_KERNEL_EMIMPU_SET`). Tanpa loader CONNSYS dan
  tanpa `mtk_wifi_power=1`; loader hanya menyisakan 4 MiB itu di luar peta RAM XNU
  (`BOARD_XNU_MEM_SIZE 0x3f000000`, tanpa syarat).
- **Take 1** (`output/rosemary-emi-1797079941/`, epoch 1797079941, image `e2e54dca…`; log
  `logs/emi-xnu-1797079941/`: console 261.262 B `89de5ca6…`, pmsg 9.912 B `3e92a6bc…`): XNU
  boot normal, `mtk_emi=1` dibaca, tetapi register `0x380` berisi **`0x8000`**, bukan nol —
  policy `FOREIGN` menolak:
  `window 0xff000000 + 0x400000, remap 0x8000/0x1000: owned by someone else` /
  `window not taken; remap and MPU region 27 untouched`. Watcher 140 s, Android A kembali
  otomatis, tanpa panic.
- **Identitas register (dari source vendor)**: `0x380` adalah `CONSYS_EMI_MAPPING_OFFSET` —
  remap milik CONNSYS sendiri (`connectivity/common/common_main/platform/mt6785.c`,
  `consys_emi_set_remapping_reg()` menulisnya tanpa syarat tiap power-on); MD direct path
  memakai `0x39c`, dan penulisan jalur GPS di `gps_emi.c` di-`#if 0`. Nilai `0x8000` =
  `0x80000000 >> 16`, yaitu window WLAN Android dari boot sebelumnya yang bertahan melewati
  warm reset. Karena XNU tidak menjalankan WLAN/GPS/modem, nilai itu stale — vendor pun
  menimpanya di setiap power-on. Policy diubah: non-nol yang bukan milik kita = `STALE`
  (diambil, nilai lama dicetak), `ALREADY` tetap melewati zero/remap. Tes host
  `tools/mt6785-test/emi_test.c` diperbarui (termasuk kasus `0x8000/0x1000`).
- **Take 2 (BERHASIL)** (`output/rosemary-emi-1797080429/`, epoch 1797080429, image
  `4a4f58cf…`, kernel `be9c3237…`; log `logs/emi-xnu-1797080429/`: `console-ramoops`
  261.264 B sha `d14dfc9c…`, `pmsg-ramoops-0` 11.013 B sha `8b8b02ba…`), verbatim:
  `mtk6785emi: window 0xff000000 + 0x400000, remap 0x8000/0x1000: stale from the previous boot, taking it`;
  `mtk6785emi: 789195 words were not zero`; `mtk6785emi: remap now 0xff00/0x1000`;
  **`mtk6785emi: MPU region 27 dgroup 1: smc=0`**; **`dgroup 0: smc=0`**;
  `mtk6785emi: done; the window is XNU's`.
  Jadi TF-A menerima kedua dgroup dan me-LOCK region 27; window kini milik XNU.
- **Run sehat**: Mali 900 MHz/875 mV (`VOSEL 0x1c -> 0x4c`, MFGPLL ABIST 899996 kHz) dua job
  `0xc0ffee01` lulus step 6/6; touch epoch sama tanpa error I²C; charger rev 3; keys; `xnusys`
  read-only; **tanpa panic**, `=== end of watcher snapshot ===`, `starting Android`. Android A
  kembali otomatis setelah ±208 s. `misc` 64 byte nol; `boot_a` dipulihkan dari
  `backup/2026-12-06-current/boot_a.img` lewat fastboot (Power+Volume Down), baca-balik
  sha `1ea6e71e…`, slot `_a`, `sys.boot_completed=1`, root `u:r:ksu:s0`; `boot_b` tetap
  OrangeFox.
- **Berikutnya**: tahap C — salin ROM patch BT/Wi-Fi ke window ini dari XNU (body file − 48 B
  header WMT; MCU patch sudah lolos dari loader), lalu tahap D (BTIF/WMT) dan E (firmware
  WLAN). Window + MPU yang sekarang dimiliki XNU adalah prasyaratnya.
- **Prompt handoff**: `docs/claude-wifi-debug.md` (untuk Claude web) memuat status terukur A/B,
  loop debug (kami kirim log persis, Claude balas patch + expected lines), dan pertanyaan desain
  tahap C — terutama dari mana tiga file patch dibaca saat runtime, karena XNU tidak punya
  driver ext4 untuk `/vendor/firmware` Android. `docs/claude-wifi-prompt.md` diberi pointer.

### 2026-12-12 (Wi-Fi tahap B: power-on CONNSYS dari XNU BERHASIL — `IP_VER` cocok, restore penuh)

- **Tujuan**: membuktikan port Claude (`mtk/mt6785/drivers/wifi/hakios.mtk6785_connsys_power.c` +
  `drivers/core/hakios.mtk6785_connsys_power.h`) menjalankan urutan power vendor MT6785 dari sisi
  XNU dengan boot-arg `mtk_wifi_power=1`, lalu mematikan dan memulihkan semuanya — tanpa loader
  CONNSYS dan tanpa `mtk_connsys_ap_cycle` (keduanya tidak boleh bersamaan).
- **Artefak**: `output/rosemary-wifipower-1797078820/xnu-flashed-slot_a.img` (37.756.928 B),
  loader 44.088 B (`-DXNU_IMAGE_EPOCH=1797078820 -DMENU_DEFAULT_XNU=1 -DXNU_WATCH_SECONDS=140
  -DXNU_RETURN_AFTER='"0"'`), payload kernel `035c3868…` + `system=flashboot.apfs` +
  `ramdisk=root.apfs`. Boot args: `epoch=1797078820 … mtk_wifi_power=1 mali_mhz=900 mali_volt=875
  gl=1 glenv=HAKIOS_EGL_IMAGE=1 fbwidth=1080 fbheight=2400`.
- **Jebakan pertama (bukan bug power)**: image pertama (epoch 1797077877) dibangun loader **tanpa
  `-DXNU_IMAGE_EPOCH`**, sehingga marker legacy `MARK_DONE` sisa run #5 membuat `boot_choice`
  melihat `loader_marker_action == LOADER_CHAIN` dan langsung `chain_android()` dua kali; XNU tidak
  pernah dicoba dan pstore tidak tersentuh. Marker legacy sudah dikosongkan jalur chain itu. Aturan:
  **setiap image sekali-jalan wajib `-DXNU_IMAGE_EPOCH=<sama dengan epoch boot-arg>`**.
  `/dev/mem` di Android diblokir (ENXIO), jadi marker tidak bisa dibaca/dinolkan dari userspace.
- **Bukti di HP** (`logs/wifipower-1797078820/`: `console-ramoops` 261.264 B sha `084c32bc…`,
  `pmsg-ramoops-0` 13.046 B sha `546e46fc…`), verbatim:
  `power test, vendor order, before: spm 0xd66bdd/0xd020dd ctrl 0x12 rgu 0` (snapshot AP sebelum
  tes: power off SPM `0x64b4d/0x4d`, proteksi partial `0x67c1000/0xd1fc0400`);
  `IP_VER 0x10020600 HW 0x8a00 FW 0x8a00 CONF 0x2 CPUPCR 0: ok`;
  `vendor off done`; `restored: spm 0xd66bdd 0xd020dd`; `restored: ctrl, rgu 0x12 0`;
  `power test done: protect req 0/0 ack 0x40000/0x400, rgu 0`; snapshot sesudah `0xd66bdd/0xd020dd`,
  proteksi partial `0x61c1000/0xd1c40400`. Status `ok` = PMIC+domain+`IP_VER` lolos.
- **`CPUPCR 0` sesuai desain**: port berhenti setelah baca `IP_VER` dengan MCU masih ditahan reset
  (`patch == NULL`); loader run #4 mencapai `CPUPCR` non-nol karena sudah menulis ROM patch dan
  melepas reset. EMI/MPU region 27 tetap milik tahap A (proteksi CONN "partial" sebelum/sesudah:
  request 0/0, hanya bit 18 dan 10 yang ter-ACK).
- Run yang sama juga mencatat Mali 900 MHz/875 mV step 6/6 (dua job `0xc0ffee01`), touch diag
  `epoch=1797078820` (0 error I²C, 1.618 post), charger rev 3, keys, `xnusys` read-only. Watcher
  140 s reset, Android A kembali otomatis; `misc` 64 byte nol.
- **Pemulihan**: `boot_a` diflash balik dari `backup/2026-12-06-current/boot_a.img` lewat
  fastboot (Power+Volume Down), diverifikasi baca-balik sha `1ea6e71e…`, slot `_a`,
  `sys.boot_completed=1`, root `u:r:ksu:s0`, BCB nol. `boot_b` tetap OrangeFox.
- **Berikutnya**: tahap A (SMC `MTK_SIP_KERNEL_EMIMPU_SET` region 27 + map 4 MiB `0xff000000` di
  XNU), lalu C/D/E (firmware runtime, BTIF/WMT, WLAN download).

### 2026-12-12 (Wi-Fi: POWER_ON run #5 — laporan disimpan watcher, bukan difoto; HP kembali ke Android A sendiri)

- **Tujuan run #5**: run #4 membuktikan MCU idle tetapi buktinya hanya foto layar karena loader
  parkir. Run #5 memakai `-DCONNSYS_PARK=0` supaya laporan power-on berlanjut ke XNU, lalu watcher
  140 s menyimpannya ke pstore. Supaya `plog_reset()` di snapshot watcher tidak menghapus laporan,
  ditambahkan `keep_buf` 16 KiB di `mtkloader.c`: isi laporan disalin di antara `keep_begin()` dan
  `keep_end()` dan ditempel sebagai span pertama di setiap snapshot `snapshot_spans()`.
- **Artefak**: `output/rosemary-poweron5-1797044945/`: loader 176.240 B sha `50928de2…`, image
  37.828.608 B sha `b3357f4b…`, payload 24.910.112 B sha `a4b35153…`, kernel sha `c5f96adf…`.
  Flag loader: `CONNSYS_EMI_SETUP=1 CONNSYS_POWER_ON=1 CONNSYS_ROMPATCH=1 CONNSYS_PARK=0
  MENU_DEFAULT_XNU=1 XNU_WATCH_SECONDS=140 XNU_RETURN_AFTER="0"`. Boot args sama dengan image iOS
  yang terbukti, hanya epoch `1797044945`.
- **Prosedur**: fastboot **lewat Power+Volume Down** (bukan `adb reboot bootloader`), tulis `boot_a`
  saja, baca balik 37.828.608 byte pertama = sha image; BCB `misc` 32 byte tetap nol.
- **Hasil**: watcher timeout, Android A kembali **otomatis** (`sys.boot_completed=1`, slot `_a`,
  root `u:r:ksu:s0`). Log tersimpan: `logs/poweron5-1797044945/console-ramoops` 261.321 B sha
  `08d52a22…` dan `pmsg-ramoops-0` 12.877 B sha `d6686439…`. Ini run pertama di mana laporan
  POWER_ON ada di pstore, bukan foto.
- **Isi `console-ramoops`** (berurutan, verbatim): `EMI window 0xff000000 + 0x400000, 823933 words
  were not zero`; `EMI remap 0xff00 / 0x1000`; `before: spm 0x434d/0x4d ctrl 0x12 rgu 0x0`;
  `emi mpu region27: smc=0x0 smc=0x0`; `vcn18+vcn33_1 on: con0 0x1c25 multi1 0x8000`;
  `vcn33_2 on: con0 0x1c24 multi2 0x8000`; `domain: status 0x434f/0x4f on`;
  `IP_VER 0x10020600 ok`; `HW 0x8a00 FW 0x8a00 CONF 0x2`; `rompatch mcu: hdr hw 0x8a sw 0x8a,
  body 0x1dfe8 -> EMI+0`; **`MCU alive reg 0x1d1e ok`**; `+0x16c 0x10241400 CPUPCR 0xf0231c7c`;
  `vendor off done: spm 0x434d/0x4d`; `restored: ... ctrl 0x12`; `protect req 0x0 ack 0x40000 |
  0x0 0x400`; `rgu 0x0 ... multi2 0x0`; `POWER_ON test: done`. Sesudahnya kernel Darwin boot
  (`BSD root: md0`) dan 337 baris SpringBoard; ekor `host_keep: 12812 bytes into pmsg`,
  `=== end of watcher snapshot ===`, `starting Android`.
- **pmsg** mengonfirmasi Mali OPP 900 (`VOSEL 0x1c -> 0x4c`), CPU big 2002 / little 1174, dan
  statistik touch tanpa error I²C.
- **Kesimpulan**: jalur power-on CONNSYS versi loader lengkap (EMI → MPU region 27 → kedua rail →
  domain → chip ID → ROM patch MCU → reset release → MCU idle → power-off vendor → restore) kini
  punya bukti di pstore, dan tidak merusak boot XNU. Sisa: patch BT/Wi-Fi (~571 KB + ~198 KB) tidak
  muat slot loader `0x40000`, jadi harus diunggah dari XNU; transport WMT/BTIF dan firmware WLAN
  juga sisi XNU.
- **Prompt handoff**: `docs/claude-wifi-prompt.md` (untuk Claude web) memuat seluruh fakta terukur
  di atas — alamat blok, offset register, tabel PMIC, SMC MPU region 27, header/offset patch ROM,
  urutan power-on/off vendor, format paket WMT, dan gaya kode repo — dengan permintaan kode
  bertahap A–F (EMI/MPU → power → patch ROM → WMT/BTIF → firmware WLAN → Apple80211).

### 2026-12-12 (Wi-Fi: POWER_ON run #4 — MCU idle tercapai: `MCU alive reg 0x1d1e ok`)

- **Image**: `output/rosemary-poweron4-1797042072/xnu-flashed-slot_a.img` (37.812.224 B,
  sha `8c9bf65e…`, loader 150.792 B sha `97acec92…`): tambah run #3 + `CONNSYS_ROMPATCH=1`
  (MCU patch dari `/vendor/firmware` unit ini, body `0x1dfe8`, di-incbin ke loader, dicopy ke
  EMI+0 setelah `IP_VER` cocok sebelum reset MCU dilepas, persis `consys_dl_rom_patch` vendor).
- **Foto run #4 diterima terbalik (upside-down)**: baris yang terbaca jelas —
  `emi mpu region27: smc=0x0 smc=0x0`, `rompatch mcu: hdr hw 0x8a00 sw 0x8a00, body 0x1dfe8 -> EMI+0`,
  `IP_VER 0x10020600 ok`, `HW 0x8a00 FW 0x8a00 CONF 0x2 CPUPCR 0x0`,
  `vendor off done: spm 0x434d/0x4d`, restore ke snapshot awal, `POWER_ON test: done`.
- **TEROBOSAN**: transkrip pengguna dari layar (setelah foto awal kebalik):
  **`MCU alive reg 0x1d1e ok`**, `+0x16c 0x10241400`, `CPUPCR 0xf02319d8`. MCU CONNSYS
  mencapai idle yang sama seperti vendor (`0x18002600 == 0x1D1E`) — bukti ROM patch MCU di
  EMI+0 + MPU region 27 adalah langkah yang hilang di run #2/#3 (`0x4fd0 TIMEOUT`).
  `+0x16c 0x10241400` adalah nilai pertama non-nol di register itu (run #2/#3: `0x0`).
- **Restore sesudah run #4 selesai**: `boot_a` diflash balik dari
  `backup/2026-12-06-current/boot_a.img` dan diverifikasi baca-balik sha `1ea6e71e…`,
  slot `_a`, `sys.boot_completed=1`, root KernelSU `u:r:ksu:s0`, baterai 100%, BCB `misc`
  32 byte pertama nol. Capture `logs/poweron-1797042072/` tetap zona EMI lama
  (console sha `6c02501c…`, pmsg sha `7b189056…`, epoch `1797037148`) — sama seperti
  run #2/#3, baris POWER_ON hanya ada di foto/transkrip layar.
- **Berikutnya** tahap Wi-Fi sisi XNU: BT/Wi-Fi ROM patch di EMI `0x80000`/`0x140000`
  (body file − header 48 B), kepemilikan EMI/MPU region 27 di XNU, lalu WMT/PDA via
  CCIF4/BTIF. Urutan power-on XNU sekarang punya semua langkah vendor yang terbukti:
  MPU region 27 (SMC) → VCN18/33 → domain → `CON_PWR_ON` → chip ID → ROM patch MCU →
  reset release → idle `0x1d1e`.

### 2026-12-12 (Wi-Fi: POWER_ON run #3 — MPU region 27 diterima SMC, bug ack step1 ketemu; MCU tetap belum idle, kandidat ROM patch)

- **Image**: `output/rosemary-poweron3-1797041572/` (image sha `651a8a1d…`, loader 27.368 B
  sha `e7508d86…`). Perubahan dari run #2: `plog_reset()` di awal report, poll ack step1
  100 ms → 1 s + cetak ack mentah saat timeout, HW/FW 32-bit penuh, poll MCU alive
  10×20 ms → 25×20 ms, dan **EMI MPU region 27 via SMC**
  (`MTK_SIP_KERNEL_EMIMPU_SET 0x82000262|0x40000000`, jalur `emi_mpu_smc_protect` di
  `mpu_v1.c`; MT6785 domain 16/align 16/region 27, APC dari `SET_ACCESS_PERMISSION`
  vendor di `consys_emi_mpu_set_region_protection`).
- **Koreksi hipotesis lama**: fungsi `set_access_emi_hw_mode`, `emi_entry_address`,
  `set_xo_osc_ctrl`, `identify_adie`, `wifi_ctrl_setting`, `bus_timeout_config`,
  `set_mcu_mem_pdn_delay`, `update_consys_rom_desel_value`, `polling_goto_idle` **tidak
  ada di `consys_ic_ops_mt6785`** sama sekali — driver vendor MT6785 juga melewatkannya.
  ACR/AFE terkonfirmasi stub kosong ("No need to do acr/afe").
- **Bug ack step1 ditemukan**: kode lama menunggu mask `0x46000` (bit 13|14|18) untuk
  step1, padahal bit 14 baru diminta di step2 (`CONN_PROT_STEP1_0_ACK_MASK` vendor =
  bit 13|18 saja). Itu penyebab `step1=0` di run #2. Setelah diperbaiki, **tidak ada
  baris timeout domain-off sama sekali** di run #3.
- **Hasil di layar (foto)** run #3: `emi mpu region27: smc=0x0 smc=0x0` (TF-A menerima
  kedua dgroup; region ter-LOCK seperti vendor); `domain: status 0x434f/0x4f on`;
  `IP_VER 0x10020600 ok`; `HW 0x8a00 FW 0x8a00` (32-bit penuh, sama);
  **`MCU alive reg 0x4fd0 TIMEOUT` tetap**, `+0x16c 0x0`, `CPUPCR 0xf03807c0`
  (run #2: `0xf018cf10` — berubah karena region 27 kini aktif, tapi MCU tetap tidak
  mencapai idle `0x1D1E`); power-off + restore ke snapshot awal penuh, `POWER_ON test: done`.
- **pstore tetap tidak berubah**: `logs/poweron-1797041572/console-ramoops` byte-identik
  dengan capture EMI lama (sha `6c02501c…`, pmsg `7b189056…`) — `plog_reset()` tidak
  membuat report bertahan melewati siklus fastboot+Android. Penyebab belum terbukti;
  bukti run tetap foto layar.
- **Langkah vendor tersisa yang nyata di MT6785**: `consys_dl_rom_patch` dipanggil dari
  `polling_consys_chipid` begitu IP_VER cocok, **sebelum reset MCU dilepas**. Diukur dari
  dmesg Android di HP ini (2026-12-12): `emi_ap_phy_addr=0xbc000000`, patch
  `soc1_0_ram_mcu_2a_1_hdr.bin` → EmiOffset `0x0` Size `0x1dfe8`, BT → `0x80000`
  (`0x8b661`), Wi-Fi → `0x140000` (`0x3044c`); body = file − header 48 byte
  (`struct wmt_rom_patch`). Vendor EMI MCU view `emi_phy_addr=0xf0068000`.
- **Run #4 disiapkan** (`CONNSYS_ROMPATCH=1`): MCU patch dari `/vendor/firmware` HP ini
  sendiri (ditarik read-only ke `/tmp/opencode/connsysfw/`, body `0x1dfe8`, sha file
  `ec2e3c12…`; **tidak di-commit**, blob vendor) di-incbin ke loader (150.792 B, muat
  sebelum slot Image `0x40000`), dicopy ke EMI+0 setelah IP_VER cocok sebelum reset
  dilepas. Image `output/rosemary-poweron4-1797042072/` sha `8c9bf65e…`. BT/Wi-Fi patch
  menyusul di sisi XNU (tidak muat di loader).
- **State HP**: Android A pulih (`boot_a` `1ea6e71e…` baca-balik, slot `_a`,
  `sys.boot_completed=1`, root KernelSU, baterai 100% status 3, BCB `misc` nol).

### 2026-12-12 (Wi-Fi: POWER_ON jalan di HP — chip ID terbaca, restore bersih; MCU alive & ack step1 timeout)

- **Run pertama salah jalur**: image `rosemary-poweron-1797040150` tanpa `MENU_DEFAULT_XNU`
  masuk Android (`console-ramoops` 31 byte: `boot: Android / starting Android`). Penyebab:
  `boot_choice()` = `MENU_DEFAULT_XNU || xnu_requested()` (`mtkloader.c:3848`). Image kedua
  ditambah `-DMENU_DEFAULT_XNU=1` → `output/rosemary-poweron2-1797040545/` (loader 30.512 B
  sha `8c7f18f8…`, image sha `af8fc906…`).
- **Procedural**: agen sempat memakai `adb reboot bootloader` (ditegur pengguna; dilarang
  AGENTS §11 — menulis `bootonce-bootloader` ke BCB `misc`). Android dipulihkan, BCB
  32 byte pertama dinolkan dari root dan terverifikasi nol, slot `_a` utuh. Semua masuk
  fastboot berikutnya lewat Power+Volume Down. Run sukses tidak menulis BCB (tetap nol).
- **Hasil di layar (foto pengguna)**: `before: spm 0x434d/0x4d ctrl 0x12`;
  `vcn18+vcn33_1 on: con0 0x1c25 multi1 0x8000`; `vcn33_2 on: con0 0x1c24 multi2 0x8000`;
  **`domain: status 0x434f/0x4f on`**; **`IP_VER 0x10020600 ok`**; `HW 0x8a00 FW 0x8a00
  CONF 0x2 CPUPCR 0x0`; setelah reset dilepas **`MCU alive reg 0x4fd0 TIMEOUT`**
  (bukan `0x1D1E`), `+0x16c 0x0 CPUPCR 0xf018cf10`;
  `domain off: protect ack timeout step1=0 step2=1 step2_1=1`;
  `vendor off done: spm 0x434d/0x4d`; restore penuh ke awal (ctrl `0x12`, req `0x0`
  ack `0x40000|0x400`, rgu `0x0`, multi1/2 `0x0`); `POWER_ON test: done`.
- **Arti**: jalur daya vendor membuat CONNSYS hidup dan register MCUconfig terbaca
  (IP_VER persis ID vendor) — chip terdeteksi. MCU belum mencapai idle `0x1D1E`:
  kandidat = langkah vendor yang di-skip di antara poll chip ID dan reset release
  (`set_access_emi_hw_mode`, `emi_entry_address`, `set_xo_osc_ctrl`, `identify_adie`,
  `wifi_ctrl_setting`, bus timeout, mem-pdn delay, rom desel) dan/atau MPU region 27
  untuk EMI `0xff000000` yang belum diprogram siapa pun. CPUPCR berubah `0→0xf018cf10`
  setelah reset dilepas, jadi CPU tidak diam total.
- **Ack step1 saat power-off**: batas poll saya 100 ms menuntut bit 13|18 ter-ACK;
  vendor memutar tanpa batas. Power-off tetap tuntas (status bit 1 bersih di kedua bank).
  Iterasi berikut: tunggu lebih lama + cetak ack mentah saat timeout.
- **pstore**: `logs/poweron-1797040545/` berisi zona run EMI lama (epoch `1797037148`,
  console sha `6c02501c…`, pmsg sha `7b189056…` sama dengan capture EMI) — baris
  POWER_ON tidak ada di zona; bukti run ini adalah foto layar (pola yang sama seperti
  AP dump/cycle). Dugaan: ring plog dilanjutkan tanpa `plog_reset()` di awal report,
  lalu boot Android menimpa ekor ring. Iterasi berikut panggil `plog_reset()` di awal
  `connsys_power_on_report()`.
- **State HP sesudahnya**: Android A pulih — `boot_a` `1ea6e71e…` terverifikasi baca-balik,
  slot `_a`, `sys.boot_completed=1`, root KernelSU `u:r:ksu:s0`, baterai 100% status 3,
  BCB `misc` nol. Tidak ada partisi lain yang ditulis.

### 2026-12-12 (Wi-Fi: loader `CONNSYS_POWER_ON` siap — urutan vendor persis, koreksi co_clock; belum dijalankan, HP tak terpasang)

- **Kontradiksi co_clock selesai**: `consys_co_clock_type()` di `mt6785.c` (lineage-23.0)
  mengembalikan `0`, jadi `mtk_wcn_consys_hw_reg_ctrl(1, 0)` **tidak** memanggil
  `consys_clock_buffer_ctrl` (XO_WCN/DCXO tidak disentuh sama sekali) dan mengambil cabang
  else: `consys_vcn28_hw_mode_ctrl(ENABLE)` + `consys_hw_vcn28_ctrl(ENABLE)` (rail VCN33_2
  2,8 V), `efuse_paldo` no-op. Rencana lama yang menyertakan XO_WCN ditinggalkan.
- **Jalur daya vendor MT6785 yang sebenarnya** (`CONSYS_PWR_ON_OFF_API_AVAILABLE=1`):
  `hw_power_ctrl` = gate CCIF4 AP (`clk_prepare_enable`) + domain `scp_conn_main` +
  `CON_PWR_ON` bit 0 di `0x10003438`. Domain di bawahnya adalah `spm_mtcmos_ctrl_conn`
  (`clk-mt6785-pg.c`): `PWR_ON|PWR_ON_2ND` → tunggu status `0x160/0x164` bit 1 → clear
  CLK_DIS/ISO → set RST_B → lepas proteksi step2/step2_1/step1. Urutan lengkap reg_ctrl on:
  `hw_vcn18_ctrl` (VCN18 + regulator_enable VCN33_1 Wi-Fi 3,3 V sekaligus) → pinmux →
  `udelay(150)` → cabang VCN33_2 → reset MCU ditahan (`RGU|bit12|key`) → gate+domain+CON_PWR_ON
  → `udelay(10)` → poll chip ID → reset dilepas → poll `0x18002600==0x1D1E`. ACR/AFE kosong
  di MT6785; ROM patch di-skip (langkah firmware berikutnya).
- **Kode**: `connsys_power_on_report()` di `mtk/loader/mtkconnsys.h` (`#if CONNSYS_POWER_ON`),
  dipanggil dari `mtkloader.c` setelah `connsys_emi_setup()` dengan `plog_eager=1`, lalu parkir
  (blok park diperluas `|| CONNSYS_POWER_ON`). Urutan on/off = vendor persis; sesudah vendor-off
  semua register yang disentuh (PMIC VCN18/VCN33_1/VCN33_2, pinmux+driving, SPM ctrl bit0-4,
  proteksi per-bit, CCU, gate CCIF4 per STA, RGU) dikembalikan ke snapshot sebelum tes.
  Semua poll dibatasi (tak ada hang loader). Basis dari DTS `consys@18002000`: mcu
  `0x18002000`, misc_off `0x180b1000` (IP_VER `+0x10==0x10020600`, CONF `+0x1c`),
  hif_on `0x18007000` (CPUPCR `+0x104`), pericfg `0x10003000`, ap_pccif4 `0x1024c000`.
- **Artefak**: `output/rosemary-poweron-1797040150/xnu-flashed-slot_a.img` (37.748.736 B,
  sha `e85d8966…`), loader 30.760 B sha `884b8ea9…`, payload 24.910.112 B (kernel +
  `system=flashboot.apfs` + `ramdisk=root.apfs`, sama seperti image EMI yang terbukti).
  Build: `DEVICE=rosemary mtk/loader/build.sh -DCONNSYS_EMI_SETUP=1 -DCONNSYS_POWER_ON=1`
  bersih; loader normal juga tetap build bersih.
- **Validasi host**: `tools/mt6785-test/run.sh` lulus (termasuk siklus AP CONNSYS),
  `tools/mtk-loader-test/run.sh` lulus. `tools/boot-args.py --check` masih gagal di dokumen
  lama yang kotor (`connsys_emi_pa` belum masuk `docs/boot-args.md`, 353 vs 354) — dari kerja
  EMI sesi sebelumnya, **bukan** dari perubahan ini (tak ada boot-arg baru).
- **Belum dijalankan**: `adb devices`/`fastboot devices` kosong saat entri ini ditulis.
  Uji berikutnya: pasang HP, flash image ini ke `boot_a`, reboot, foto layar
  `CONNSYS power-on test` s/d `POWER_ON test: done` / baris timeout, Power+VolDown →
  fastboot, pulihkan `boot_a` `1ea6e71e…`, ambil kedua pstore, nolkan BCB `misc` 32 byte.

### 2026-12-12 (UI: persen baterai MUNCUL di iOS; payload wajib membawa `system=flashboot.apfs`)

- **Baterai di UI**: `HakiosBattery` (IOPMPowerSource) terdaftar dan iOS menampilkan **99%**. Sumbernya
  `MT6359_RTC_AL_MTH` (`0x05aa`) bit 14:8, trik yang sama dengan `mtk_battery.c` tanzanite (MT6358);
  `mtk6785battery: state of charge 99% (RTC_AL_MTH 0xe30c)` lalu
  `HakiosBattery: the battery's power source is up: 99%, not on a charger`. `CONFIG_HAKIOS_BATTERY=y`
  untuk rosemary; laporan ditunda 20 detik agar IOService dibuat setelah kernel settle; stub
  `hakios_battery_report()` ditambahkan untuk build tanpa BATTERY. Helper `mtk6785_soc_from_rtc()`
  + tesnya (73/100/>100).
- **Akar kegagalan 3 image XNU sebelumnya**: payload harus memuat entri **`system` =
  `userland/flashboot.apfs`** (4 MiB, sha `5bb97adf…`). Image pool2/stall2 punya entri itu; image yang
  saya bangun hanya `kernel` + `ramdisk`, sehingga XNU tidak punya flashboot volume dan berhenti
  (panic `exec /sbin/launchd` atau layar log). Setelah `system` dimasukkan, image langsung boot ke
  SpringBoard. Perintah: `python3 xnuloader/mkpayload.py -o build-payload.bin kernel=hakios-kernel
  system=userland/flashboot.apfs ramdisk=userland/root.apfs`.
- **Bukan bug loader**: loader baru (dengan marker/epoch/CONNSYS) terbukti sehat; kontrol dengan kernel
  pool2 + `system` juga boot.
- **Layar**: `MiniIOMobileFramebuffer: display 1080x2400 on a panel of 1080x2400 (4320 bytes per row)`.
  `BOARD_DISPLAY_SCALE` ditambahkan (loader menulis `/chosen/display-scale`), rosemary = **3**
  (360x800 pt di 1080x2400). Catatan: panel 1080 lebar memberi 360 pt, bukan 375 pt iPhone; untuk
  ukuran iPhone penuh, image uji memakai `fbwidth=1125 fbheight=2436` (iOS 375x812 pt) dan swap
  menskalakan ke panel. `MiniIOMobileFramebuffer.cpp` hanya menimpa `display-scale` bila `fbscale`
  di-set dan bukan 3 (default 3 = lewati blok itu).
- **Status charger**: `hakios_mtk6785_charger_state()` (dari MT6360 `PWR_RDY` + `CHG_STAT` di touch worker)
  dipakai laporan baterai; iOS menampilkan ikon petir saat di charger (`external=1`, status charging).
- **Ukuran vs glitch**: `fbwidth=1125 fbheight=2436` memberi layout iPhone penuh (CC pas) tetapi gambar
  diskalakan ke panel tiap frame sehingga `fb_flip` mati dan muncul glitch buka/tutup app. `1080x2400`
  (iOS 360x800 pt) mempertahankan flip → **tanpa glitch**, dengan ikon/CC sedikit lebih besar.
  Pilihan akhir sesi: 1080x2400 (glitch-free).
- **Open**: bar merah tipis di status bar iOS dengan teks seperti `r:45028538` (muncul di kedua ukuran;
  tidak ada overlay merah di userland/`inject_sb`, tidak bereaksi saat disentuh — jadi item status
  non-interaktif, tersangka jalur telephony/SIM stub atau indikator sistem). Ukuran ikon bisa
  dikecilkan lain waktu tanpa mematikan flip (mis. pendekatan artwork/zoom).
- **Status HP**: `boot_a` sudah direstorasi dari `backup/2026-12-06-current/boot_a.img`
  (`1ea6e71e…`), slot `_a`, `sys.boot_completed=1`, root `u:r:ksu:s0`, baterai Android 99%.
- **Bahaya packaging (2026-12-12 07:52)**: `FLASHBOOT=1 REST=1 userland/build.sh` menghasilkan
  `flashboot.apfs` **976 MB** (ikut membawa OS cryptex/dyld cache) dan `root.apfs` 4 MiB — tidak bisa
  dipakai di `boot_a` 64 MB. Artefak yang terbukti: `flashboot.apfs` 4 MiB sha `5bb97adf…`,
  `root.apfs` 5.853.184 B sha `e5a0e3ba…`; keduanya bisa diambil kembali dari
  `output/rosemary-charger-1797035949/build-payload.bin` (entri `system`/`ramdisk`). Kode hook bar
  merah sudah ada di `inject_sb.c` tetapi belum masuk image sampai packaging ini diperbaiki.
- **EMI (loader, opt-in `CONNSYS_EMI_SETUP`)**: window 4 MiB di `0xff000000–0xff3fffff` (16 MiB
  aligned), zero, lalu `INFRACFG_AO 0x10001380 = PA>>16`, `0x10001388 = 0x1000`; saat flag aktif
  `BOARD_XNU_MEM_SIZE` menyusut ke `0x3f000000`. Image diagnostik parkir:
  `output/rosemary-emi-1797036616/xnu-flashed-slot_a.img` (belum dijalankan).

### 2026-12-11 (Wi-Fi: siklus AP CONNSYS terisolasi BERHASIL di HP, dijalankan dari loader)

- **Bukti layar (foto pengguna) sebelum siklus**: `SPM cfg 0x1`, `status 0x434d/0x4d` (bit power 0 di
  dua bank), `ctrl 0x12` (ISO|CLK_DIS), `protect bits 13|14|18: req 0x0 ack 0x40000`,
  `protect bit 10: req 0x0 ack 0x400`, `raw 0x0 0x61c1000 | 0x0 0xd1dc0400`, `MCU reset 0x0 released`.
  Jadi **ACK bukan request**: boot chain tidak pernah meminta proteksi 13/14; bit 18 dan 10 hanya
  ter-ACK bawaan.
- **Hasil siklus**: `CYCLE test: ok`, `CYCLE cleanup: ok`. Sesudahnya `req 0x46000/0x400` =
  `ack 0x46000/0x400` (`raw 0x46000 0x61c7000 | 0x400 0xd1dc0400`), `ctrl` kembali `0x12`,
  `status 0x434d/0x4d` (dingin), `MCU reset 0x0` (dikembalikan ke released). Artinya: reset ditahan →
  proteksi step1 (13|18), step2 (14), step2_1 (10) di-SET dan di-ACK → `PWR_ON` + `PWR_ON_2ND`
  di-ACK di kedua bank → dimatikan lagi → proteksi tetap terpasang → reset MCU dikembalikan.
- **Perubahan guard**: entry `mtk6785_conn_ap_cycle()` sekarang **membangun** proteksi sendiri
  (urutan: reset MCU → `protect_bus(io, true)` → power), bukan menolak bila belum terpasang. Tes baru
  `test_establish_protection` memakai state terukur di atas; fake mengizinkan tulis RGU saat domain
  dingin dan tulis INFRA saat dingin maupun saat repair. `sh tools/mt6785-test/run.sh` lulus.
  Kernel dibangun ulang sesudahnya: `hakios-kernel` 14.856.192 B sha256 `bc99dd12…` (18:47).
- **Jalur loader (tanpa XNU)**: `mtk/loader/mtkconnsys.h` menambah `CONNSYS_AP_DUMP` (read-only, cetak
  besar lalu parkir) dan `CONNSYS_AP_CYCLE` (meng-include `.c` kernel yang sama, dijalankan sebelum
  XNU, hasil dicetak lalu parkir); `mtkloader.c` menambah `plog_flush()` setelah `plog_reset()` saat
  boot. Ini dipakai karena dua image XNU sebelumnya tidak bisa dipakai: epoch `1796986281` panic
  `exec of /sbin/launchd failed, errno 2` (ramdisk pool2 lama), epoch `1796987206` dengan
  `userland/root.apfs` yang benar tetap tidak kembali (layar log, tanpa reset watcher), dan pada
  kedua run zona pstore tetap berisi log epoch `1796983952`. Penyebab XNU belum terbukti.
- **Artefak**: `output/rosemary-connsysdump-1796988005/` (image `33fb76ac…`, loader `b21f87ca…`),
  `output/rosemary-connsyscycle-1796988885/` (image `7d05dcce…`, loader `918e6cb8…`).
- **Status HP sesudahnya**: `boot_a` `1ea6e71e…` (Android + KernelSU), slot `_a`,
  `sys.boot_completed=1`, root `u:r:ksu:s0`, BCB `misc` 32 byte pertama nol.
- **Belum**: upload firmware/WLAN, kepemilikan EMI, rail/XO, pinmux, CCIF, dan akses radio MMIO.
  Siklus ini hanya power switch AP-side; supply dan XO tidak disentuh.

### 2026-12-11 (Wi-Fi: siklus AP terisolasi + katalog boot-args memindai working tree; host saja)

- **Katalog boot-args**: `tools/boot-args.py` sekarang memakai `git ls-files --cached --others --exclude-standard`
  pada direktori sumber, jadi driver baru yang belum di-`git add` (CONNSYS/PMIC MT6785) ikut terpindai; file
  ignored dan di luar pohon tidak. Hasil: **353 argumen** (303 kernel, 14 loader, 46 user space).
  `docs/boot-args.md`, `configs/boot-args.lst`, `configs/symbols.tsv` diregenerasi; argumen baru:
  `mtk_connsys_probe`, `mtk_connsys_ap_cycle` (grup Wi-Fi), `mtk_battery_probe` (Chip/PMIC),
  `mtk_charger_probe` (Touch). Pola grup juga mengenali nama driver `mtk6785_*`/`mt6833_*` sehingga
  `mali_mhz`/`mali_volt` kembali ke GPU, `ufs_*` ke Storage. `tools/boot-args.py --check` dan
  `python3 tools/boot-args-test.py` lulus, termasuk kasus baru: driver belum di-stage harus terpindai,
  file ignored/luar pohon tidak, dan argumen MT6785 masuk grup yang benar. Catatan: `git diff --check`
  menandai trailing tab di `configs/symbols.tsv`; itu format kolom ketujuh (kosong) yang dibutuhkan
  `tools/hakios-config.py:load_generated()` (`len(f) < 7` → baris dilewati), bukan spasi tak sengaja.
- **Guard siklus AP**: setiap penulisan power request dan setiap SET proteksi sekarang memeriksa ulang
  isolasi + reset MCU (dan request/ACK) sebelum menulis. Tes baru: isolasi hilang setelah request
  pertama, reset hilang setelah request off pertama, reset hilang saat repair. `sh tools/mt6785-test/run.sh`
  lulus; cakupan inti CONNSYS 94,12% baris / 91,25% cabang (ASan/UBSan).
- **Probe read-only** kini juga mencetak request dan ACK yang sudah dimask ke bit CONN
  (`13|14|18`, `10`), supaya run berikutnya langsung menjawab "request kurang" vs "ACK tidak datang".
- **Verifikasi vendor proteksi**: `clk-mt6785-pg.c` memakai `INFRA_TOPAXI_PROTECTEN` 0x220 / SET 0x2a0 /
  CLR 0x2a4 / ACK `STA1` 0x228, dan bank kedua 0x250 / SET 0x2a8 / CLR 0x2ac / ACK `STA1_1` 0x258 —
  cocok dengan `drivers/core/hakios.mtk6785.h`. Step1 (bit 13|18) dan step2 (14) ACK di bank pertama,
  step2_1 (10) di bank kedua. Urutan vendor: **power-down** SET proteksi step1 → step2 → step2_1 (ACK
  tiap langkah) → ISO=1 → CLK_DIS=1 → RST_B=0 → PWR_ON=0 → PWR_ON_2ND=0; **power-on** PWR_ON=1 →
  PWR_ON_2ND=1 → tunggu `PWR_STATUS`/`PWR_STATUS_2ND` → CLK_DIS=0 → ISO=0 → RST_B=1 → lepas proteksi
  step2/step2_1/step1.
- **Snapshot lama tetap ditolak**: log 2026-12-10 (`0x67c1000/0xd1fc0400`) hanya meng-ACK bit 18
  (bank 0) dan 10 (bank 1); 13/14 tidak pernah diminta pada boot itu, jadi `protect_bus(io, false)`
  berhenti tanpa menulis. Keputusan apakah siklus boleh **menyetel sendiri** proteksi yang belum ada
  (urutan aman: reset → proteksi → power) ditunda sampai probe read-only menunjukkan isi request di
  perangkat; kontrak sekarang tetap "tolak power-up bila belum sepenuhnya terlindungi".
- **WMT/firmware (lineage-23.0)**: `WMT_SOC.cfg` 166 B berisi `co_clock_flag=1`,
  `wifi_ant_swap_mode=1`, `bt_tssi_from_wifi=3`, `coex_wmt_ant_mode=1`, `wmt_gps_lna_enable=0`.
  `wmt_launcher` lineage-23.0 33.064 B (sha256 `e06038d7…`, berbeda dari salinan lineage-24.0) memakai
  `/dev/stpwmt` + `WMT_IOCTL_SET_ROM_PATCH_INFO`, membaca patch dari `/vendor/firmware` (fallback
  `/system/etc/firmware`) dan `WMT.cfg`. Alamat EMI **tidak** datang dari launcher: kernel mengambilnya
  dari `consys-reserve-memory` (4 MiB dinamis, 16 MiB-aligned) + `wifi-reserve-memory` 3 MiB, jadi XNU
  harus punya reservasi/remap sendiri sebelum upload firmware.
- **Validasi host**: `tools/hakios-device.py check rosemary` lulus; `make rosemary_defconfig` + `make config`
  (drivers: mali keys touch pmic ufs connsys); `tools/make-kernel.sh -j4` membangun `hakios-kernel`
  14.856.216 B sha256 `82b46654ca3d9fc77253417090ea5fa13c6bc5d6f1ee076215809d6dd5f2dbda`, simbol
  `_hakios_mtk6785_connsys_probe_init` dan `_mtk6785_conn_ap_cycle` ada. Kegagalan exit 2 tetap hanya
  pemeriksaan symbol-set kext seperti biasa.
- **Belum**: tidak ada aksi perangkat, tidak ada upload firmware, tidak ada akses radio MMIO, tidak ada
  patch ditulis. Boot-arg `mtk_connsys_probe=1`/`mtk_connsys_ap_cycle=1` tetap default mati di config.

### 2026-12-10 (sampling GPIO 1 ms: 10/10 swipe pendek masuk)

- **Bukti**: `logs/gpio1ms-1796875700.BsHGeL/`, epoch `1796875700` cocok di boot-args dan pmsg.
  `console-ramoops` 261.247 B (`edee6a59…`), `pmsg-ramoops-0` 11.598 B (`d4527d90…`);
  watcher menyimpan 11.533 B `host_keep`, tanpa drop. Reset tetap timeout watcher → fastboot,
  lalu pengguna `set_active a`; capture membuktikan `_a`, boot selesai `1`.
- **Hasil sentuhan**: pengguna melaporkan **10/10 swipe pendek masuk**, tap Settings langsung,
  buka/tutup aplikasi responsif. Masih terasa beberapa ms di belakang Android; scroll masih
  lambat; swipe tepat setelah pindah aplikasi kadang tidak merespons sampai ~1 detik.
- **Angka driver**: ringkasan terakhir (127,661 s) mencatat 95.229 poll, 1.793 sampel GPIO1 low,
  3.757 baca, **0 error I²C**, **989 post** (`57 DOWN`, `56 UP`), jeda poll maksimum 8,246 ms,
  transfer maksimum 3,256 ms, capped 4. Hanya 7 reject `header=0 active=1` (vendor juga menolak);
  **0 mismatch count positif**. Run 4 ms hanya 124 post (`48 DOWN`, `47 UP`) dan 556 baca.
- **Pembanding Android**: `getevent -lt /dev/input/event3` (`fts_ts`) selama 19,12 s mencatat
  41 sentuhan dan 523 `ABS_MT_POSITION` (~55/detik, ~12,7 posisi per sentuhan). XNU kini
  ~17,3 post per sentuhan. Gestur tidak identik, jadi ini indikasi setara, bukan uji terkontrol.
- **Trace hilang**: 2.679 baris `tl: a` unik memenuhi jendela 256 KB terakhir; pada ~1,1 s
  terakhir SpringBoard bangun tiap ~560 µs dengan commit kosong ~2 µs, satu baris log per turn.
  Itu mendorong semua `tl: p/i/g/s/v` keluar dari pstore, jadi lokasi delay scroll dan jeda
  transisi belum bisa dibuktikan. `inject_sb.c` sekarang hanya menulis turn dengan commit
  ≥ 2 ms atau tidur ≥ 16 ms; `libhakios.sb.dylib` 90.480 → 90.504 B.

### 2026-12-11 (stall 4 app: bukan memori, bukan I/O, bukan GPU — overlay backboardd)

- **Artefak/log**: `output/rosemary-stab-1796983531`, `output/rosemary-stab-1796983952`;
  log `logs/stab-1796983531.HkZR6O/`, `logs/stab2-1796983952.2zo85i/`. Image menambah benchmark
  baca flash di init dan baris `memory:` tiap 10 s; kernel/loader sama dengan pool2.
- **I/O flash (diukur di HP)**: 32 MB berurutan dari subcache dyld **99 ms (~331 MB/s)**;
  2000 baca 4 KB acak **55 ms (27 µs/baca, ~147 MB/s)**. Jadi app launch tidak dibatasi flash.
- **Memori saat stall**: `available` stabil **310–319 MB**, `wired` 610–618 (ramfs 160–164,
  surfaces 20), compressor 5–7 MB, **tidak ada kill/jetsam** dan jumlah program tetap 85–87.
- **Stall reproducible**: run 1 gap 37,1 s (frame 118→136), run 2 gap 28,7 s (frame 96→135).
  Selama gap **tidak ada GL call, tidak ada swap, tidak ada `tl: w`** — window server tidak
  memanggil apa pun; jadi bukan driver/GPU/display yang memblokir.
- **Spinner**: satu-satunya baris terkait adalah `backboardd[67] [BootUI] Cleaning up
  <BKDisplayRenderOverlaySpinn... visible = NO ... Destroying context: <CAContext: ...>` pada
  17:14:30 (≈130,8 s). Itu **overlay boot/respring bawaan backboardd**, bukan app. SpringBoard
  tetap **PID 70** sepanjang sesi (609 baris), backboardd PID 67; **tidak ada respring/relog**.
  Setelah overlay dibersihkan UI kembali; gap sesudahnya bisa berarti layar diam (tidak disentuh).
- **Kesimpulan**: sisa stall 4 app adalah **penantian di userland** (overlay backboardd /
  transisi app), bukan memori, I/O, GPU, atau clock. Kandidat kuat: timeout jaringan/layanan
  saat app berat dibuka (WiFi belum jalan). Uji pembeda berikutnya: 4 app **lokal saja**
  (Settings, Photos, Files, Clock) — kalau spinner tidak muncul, penyebabnya jaringan.
- Android A dipulihkan `1ea6e71e…`, active 0, root utuh.

### 2026-12-10 (delete ditunda: frame transisi 2,4 ms; 4 app berhenti gambar 38 s)

- **Artefak/log**: `output/rosemary-pool2-1796908107/pool2-boot_a.img` (sha `84ae7c67…`), log
  `logs/pool2-1796908107.O1WA7C/`. Kernel menambah hitungan waktu tiap job GPU (histogram 5 s +
  job ≥2 ms); userland `eagl.c` menunda `glDeleteTextures` satu frame (`dead_flush()` di
  `frame_begin`, nama yang dipakai lagi dibatalkan lewat `dead_keep()` di bind/attach).
- **Hasil pengguna**: jauh lebih baik, **tidak relog**, frame drop tinggal sedikit. Di jendela
  log terakhir (frame 126–185): `tl: slow` tinggal 18 (16 `glFlush` 35 ms, satu draw 8,9 ms, satu
  link 4,1 ms); **tidak ada lagi `glDeleteTextures` lambat** (sebelumnya 2×, 51 ms). Frame: median
  **2,4 ms**, p90 10,8, maks 18,5; hanya 2 dari 120 frame >16,7 ms, **0** >33 ms.
- **Temuan baru**: pada tes 4 aplikasi, **semua gambar berhenti 38 detik** (127,36 s → 165,33 s;
  `tl: g`, `tl: v`, `tl: w`, `tl: s` semuanya berhenti), layar hitam + spinner peluncuran, lalu UI
  kembali dan watcher 180 s menutup run. Sistem tetap hidup (launchd menulis log terus), **tidak
  ada panic, tidak ada job GPU gagal, SpringBoard tetap PID 66, tidak ada relog**. Jadi bukan
  crash/GPU: kandidat kuat tekanan memori/paging saat aplikasi berat diluncurkan. Memori akhir:
  `free 16, available 309, wired 619 (ramfs 165), compressor 2 (holding 6) MB` — jendela XNU ~1 GB
  dengan 619 MB wired.
- **GPU**: 2 client, 40.343 job chain, 0 gagal; job fragment rata-rata 672 µs, 143 job ≥1 ms
  (maks 3,7 ms) tetapi total GPU hanya 405 ms/40 s — GPU bukan penyebab berhentinya gambar.
- **Tindakan**: Android A dipulihkan (`boot_a` `1ea6e71e…`, active 0, root `u:r:ksu:s0`).
- **Berikutnya**: selidiki stall 38 s itu (memori/paging/IO saat 4 app), bukan shader/draw lagi;
  coba hilangkan tekanan console/serial (`serial=`) dan kurangi wired (ramfs 165 MB) sebelum
  menambah aplikasi.
- **Prioritas disepakati pengguna 2026-12-10 (urutan final)**: tetap pakai window **1 GB** dulu.
  1. **Stabilkan** — hilangkan stall 38 s saat 4 app, kurangi wired/ramfs, tes berulang sampai
     tidak ada freeze. Jangan lanjut sebelum ini beres.
  2. **Driver battery + charger** — persentase dari MT6359 FGADC/BATON dan status MT6360 supaya
     UI menampilkan baterai dan cas.
  3. **WiFi MT6631** — CONNSYS + firmware vendor tree.
  4. **Multi-range 2 GB** — beri XNU blok atas `0xFFE00000`–`0x13FFFD FFF` (ubah `arm_vm_init`/
     pmap + loader). Ini prasyarat realistis untuk langkah 5.
  5. **Full rootfs** — seluruh rootfs IPSW (7,9 GB) di `xnusys`, semua LaunchDaemon, semua app;
     baru stabil kalau langkah 4 sudah ada.

### 2026-12-10 (shader cache di /private/var/mobile juga gagal; 4 app berat)

- **Artefak/log**: `output/rosemary-poolcache2-1796906997`, `logs/poolcache2-1796906997.t6OnwL/`.
  Path `/private/var/mobile/mesa-cache`; log tetap `MESA: error: export failed`. Jadi OSMesa
  tidak bisa menulis cache di userland ini, bukan soal path `/tmp` saja.
- **Hasil pengguna**: 4 aplikasi berat; frame drop per app. Bukan memory pressure; recompile
  shader/program per context/app tetap terjadi. **Disk shader cache dihentikan permanen**.
- **Tindakan**: Android A dipulihkan `1ea6e71e…` (active 0, root `u:r:ksu:s0`), tidak ada image
  uji tertinggal. Kandidat terbaik tetap **pool-only** (3 BO full-screen): 96→7 slow call,
  alokasi tekstur hilang. Sisa drop butuh program/context reuse atau defer delete, bukan cache
  disk/clock/RAM.

### 2026-12-10 (Mesa shader cache gagal: 47 compile/41 link, Safari relaunch)

- **Artefak/log**: `output/rosemary-poolcache-1796906341`, `logs/poolcache-1796906341.RGNBAX/`.
  `MESA_SHADER_CACHE_DIR=/private/var/tmp/mesa-cache` lewat `glenv`; image pool + GPU 900 +
  `glslow=2000`.
- **Hasil**: pengguna merasa **lebih berat** dan Safari kadang **relaunch/relog**. Log
  `hakios-gl: glCompileShader 47`, `glLinkProgram 41` — program dibuat ulang per context/app;
  disk cache tidak menolong (path/context) dan menambah I/O. Bukan memory pressure; pool 33 MB.
- **Tindakan**: shader cache dibuang; Android A dipulihkan `1ea6e71e…`, active 0, root utuh.
  Pool-only (tanpa shader cache) tetap kandidat terbaik; sisa drop adalah recompile per app +
  `glDeleteTextures` 37 ms, bukan clock/RAM.
- **Kesimpulan**: perbaikan berikutnya butuh **program/context reuse** atau defer delete, bukan
  cache disk; pekerjaan userland/Mesa lebih dalam.

### 2026-12-10 (pool 3 BO full-screen: alokasi tekstur hilang, sisa shader/delete)

- **Artefak**: `output/rosemary-pool-1796905653/pool-boot_a.img`; log
  `logs/pool-1796905653.428r7X/`. Tiga BO 11 MB (`MALI_POOL=3`) dialokasikan saat user client
  start dan dipakai ulang untuk snapshot 1080×2400/1086×2406.
- **Hasil**: slow call turun dari **96 jadi 7**. Alokasi `glTexImage2D` full-screen di transisi
  hilang (satu 23,6 ms hanya saat startup, before first draw). Sisa: `glCompileShader` 15,8 ms +
  `glLinkProgram` 25,2 ms, `glDeleteTextures` 2× (51,5 ms, maks 37,4), satu `glDrawElements`
  2,9 ms. Pengguna: mendingan, tetapi still frame drop saat buka aplikasi.
- **RAM**: pool 33 MB wired + cache; window XNU ~1 GB. Bukan tekanan RAM; tidak ada log
  memory-pressure/swap. `glDeleteTextures` 37 ms adalah biaya delete/sinkron tekstur, bukan
  kehabisan RAM.
- Android A dipulihkan `1ea6e71e…`, active 0, root utuh.

### 2026-12-10 (profil Settings→Safari: 186 draw + shader + tekstur full-screen)

- **Artefak/log**: `output/rosemary-gpu900gls-1796904753`, `logs/gpu900gls-1796904753.5H18Kb/`.
  GPU 900/CPU 2002; `glslow=2000`; Android A dipulihkan `1ea6e71e…`, root.
- **Temuan**: transisi Settings→Safari punya frame **129,9 ms dengan 186 draw**. Slow call:
  `glDrawElements` 60×/190 ms (maks 18,3), `glTexImage2D` 9×/76,6 ms (maks 17,5),
  `glLinkProgram` 4×/38 ms (maks 22,8), `glCompileShader` 14,1 ms. Tekstur full-screen
  **kosong** 1086×2406 12,5 ms, 1007×2228 17,4 ms, 1080×2400 9,8–14,7 ms — alokasi BO,
  bukan upload.
- **Kesimpulan**: sisa stutter = biaya CA/Mesa per-draw + kompilasi/link shader + alokasi
  tekstur full-screen. GPU 900 tidak menghilangkannya; 7 core/little 2,0 juga tidak menyentuh
  draw single-thread. Perbaikan berikutnya: cache tekstur full-screen yang dipin, cache
  program/shader, atau pengurangan draw; bukan clock lagi.

### 2026-12-10 (GPU 900 MHz @ 875 mV nyata; sisa drop = CA draw)

- **Artefak**: `output/rosemary-gpu900b-1796904085/gpu900b-boot_a.img`, epoch `1796904085`.
  Log `logs/gpu900b-1796904085.nJwpPn/`: `VGPU 575000 -> 875000 uV` VOSEL `0x4c`,
  `MFGPLL ABIST 899996/899996 kHz`, `mfg_sel 1`, OPP 0. Jadi 900 MHz benar (image gpu900
  pertama masih 420 karena replace boot-arg salah).
- **Hasil pengguna**: lebih baik, tetapi frame drop masih ada saat buka/tutup Settings/Safari
  dan Control Center. GPU bukan bottleneck; clock tetap **fixed 900** (tidak ada DVFS), berbeda
  dari Android yang idle rendah/boost.
- **Sisa**: draw CoreAnimation/shader/tekstur; clock CPU/GPU tidak menjamin hilang. CPU big
  2002, little 1174; 7 core/little 2,0 GHz adalah bring-up platform, bukan flag, dan belum
  tentu menghilangkan drop single-thread CA.
- Android A dipulihkan ke `boot_a` rooted `1ea6e71e…`, active 0, root utuh.

### 2026-12-10 (power jalan; volume keypad 0xffff; battery UI belum ada)

- **Power button**: bekerja setelah `buttons=2` dimasukkan ke boot args (sebelumnya driver
  `hakios.mtk6785_keys.c` tidak pernah start; power lewat MT6359 TOPSTATUS).
- **Volume**: **berfungsi setelah keypad di-init**. `hakios.mtk6785_keys.c` sekarang menulis
  `KP_EN=1` (`0x24`) dan debounce 1024 (`0x18`) seperti `mt6768/hal_kpd.c`; log
  `mtk6785keys: volume up down (keypad 0xfdfe, PMIC 0xe)` dan `24 presses`. `inject.c` sudah
  memetakan `HAKIOS_BUTTON_VOLUME_UP/DOWN` ke HID consumer. **HUD volume di UI belum muncul**;
  itu komponen SpringBoard/MediaRemote, bukan keypad.
- **Battery percentage/charger UI**: charger sudah terbaca read-only (MT6360) dan BATON
  melaporkan presence, tetapi **belum ada power source/fuel gauge** yang memberi capacity ke
  Darwin, jadi UI tidak bisa menampilkan persentase. Sumber vendor ada di clone
  `drivers/power/supply/mediatek/battery_meter.c` (FGADC, profil baterai); implementasi XNU-nya
  pekerjaan driver terpisah, bukan boot-arg.
- **Clone kernel pengguna**: `/home/java/android_kernel_xiaomi_mt6785`, `lineage-23.0`,
  commit `a5f47f1ec6ca9f35345454ed7dd42e9882eafc91`, dicatat juga di §6.1.

### 2026-12-10 (epoch baru: XNU boot di slot A, watcher kembali ke Android sendiri)

- **Artefak**: `output/rosemary-newepoch-1796899715/newepoch-boot_a.img`, epoch `1796899715`,
  37.746.688 B; kernel/payload cache2 (CPU 2002, GPU 420/650, cache best-fit, flip), loader
  epoch baru. Di-flash ke `boot_a` lewat fastboot; **XNU boot** (tidak lagi `chain_android`),
  SpringBoard jalan.
- **Watcher return**: setelah 180 s, HP kembali ke Android A **sendiri** (tanpa fastboot manual).
  Ini keberhasilan watcher return di slot A; Android A kemudian dipulihkan ke `boot_a` rooted
  `1ea6e71e…` + `misc-a-after-set-active-a.img`, active 0, root `u:r:ksu:s0` utuh.
- **Stutter buka/tutup aplikasi**: log `logs/newepoch-1796899715.8yFep1/`. Satu draw **92 ms
  dengan 31 draw** pada transisi; cache BO 47 hit/465 miss (54,8 MB), GPU busy 19% (2,5 ms).
  Bukan GPU/touch/clock; biaya CA/shader/tekstur saat transisi.
- **GPU 900/CPU 7 core belum dilakukan**. GPU 900 butuh `mali_volt=875` (OPP 0) dan hanya
  membantu spike GPU, bukan draw CA. CPU 7 core adalah bring-up platform (GIC redistributor,
  CPU node, OPP/rail), bukan flag; little 2,0 GHz juga butuh transisi PLL yang aman karena
  loader berjalan di cluster little.

### 2026-12-10 (slot B langsung fastboot; flip5 dipulihkan)

- Setelah `bootctl set-active-boot-slot 1` + reboot, HP **langsung masuk fastboot**, tanpa log
  XNU baru (pstore tetap dari run sebelumnya). Ini perilaku LK terhadap slot B yang sudah
  ditandai gagal/retry habis setelah beberapa reset watcher, bukan panic XNU dan bukan bukti
  cache2 tidak boot (cache2 pernah boot dan mencatat 57–60 fps).
- Android A sehat (`_a`, boot selesai `1`); `boot_b` dikembalikan ke **flip5**
  (`8b9d0836…`, glitch hilang, stabil). Pemeriksaan 2026-12-10: `bootctl` melaporkan
  current/active `0/0`, **kedua slot bootable**, dan 32 byte pertama `misc` nol (BCB tidak
  menyimpan perintah). Jadi tidak ada metadata kotor yang perlu dibersihkan; fastboot langsung
  itu perilaku retry LK, bukan `slot-unbootable`. Uji B berikutnya cukup dari Android A dengan
  `bootctl set-active-boot-slot 1` seperti biasa.
- **BCB ditemukan dan dibersihkan**: 32 byte pertama `misc` berisi `bootonce-bootloader` dari
  `adb reboot bootloader`. Backup `logs/misc-clear-1796898429/misc-before.img` (512 KiB, sha256
  `8523afd9…`); command dikosongkan 32 byte dan tetap nol setelah `bootctl set-active-boot-slot`.
  Namun **slot B tetap langsung fastboot** setelah BCB bersih (`slot-retry-count:b: 4`,
  `slot-unbootable:b: no`). Jadi LK menolak B karena metadata/boot-image acceptance lain
  (`boot_para`/LK), bukan BCB.
- `boot_b` dikembalikan ke **OrangeFox asli** dari `backup/2026-12-06-current/boot_b.img`
  (67.108.864 B, sha256 `20ca6f542ec304cb97b49671b7527dd38ec697b101f00ba651a6000e9aed8945`,
  dibaca balik sama). Android A aktif (`_a`, boot selesai `1`, active `0`); tidak ada image uji
  XNU di HP.
- **Percobaan tulis `boot_a` dari Android A gagal menempel**: `su dd` melaporkan 37.746.688 byte
  ditulis, tetapi pembacaan balik penuh tetap **stock rooted `1ea6e71e…`**; tidak ada reboot,
  jadi tidak ada kerusakan. Kemungkinan partisi boot aktif dilindungi dari tulis userspace.
  Untuk uji slot A harus lewat bootloader (`fastboot flash boot_a`) dengan backup dan prosedur
  restore, bukan `dd` dari Android.
- Uji XNU berikutnya butuh salah satu: (a) perbaiki metadata slot LK (`boot_para`/misc) dengan
  backup, (b) uji di slot A lewat `fastboot flash boot_a` dengan `boot_a` backup dan izin
  eksplisit, atau (c) jalur boot lain. Jangan aktifkan B lagi sebelum itu.
- **State akhir 2026-12-10**: `boot_a` stock rooted `1ea6e71e…`, `boot_b` OrangeFox
  `20ca6f54…`, active slot 0, BCB nol, Android A boot selesai `1`; root/KernelSU utuh.
- Sisa Settings/CC tetap draw/link-bound (121 draw/frame, glLinkProgram, texture full-screen),
  bukan GPU/touch/clock.

### 2026-12-10 (cache besar: scroll 57–60 fps di trace, lock layar bukan crash)

- **Bukti**: `logs/cache2-1796882708.ruIb0F/`. Cache BO 16 slot/128 MB untuk tekstur ≥1 MB;
  frame trace 3 gesture: **57,8 / 60,6 / 60,1 fps**, hanya 4% langkah >16,7 ms dan 1% >33 ms.
  Jendela 24,3 s berisi 86 frame (3/detik) bertepatan dengan `backlight minimum` + `sleepd`
  (layar terkunci), **bukan** panic/MMU fault; PID SpringBoard tetap 55.
- **Sisa**: Settings/CC masih drop; trace menunjukkan **121 draw/frame**, `glTexImage2D`
  full-screen 9–19 ms, `glLinkProgram` 46 call (7 lambat 4–9 ms), satu `glFenceSync` 43 ms.
  Cache menolong sebagian, bukan semuanya.
- **Retest**: pstore tidak berubah (ukuran/timestamp sama) — boot B kemungkinan tidak berjalan
  atau reset sebelum watcher menulis; tidak ada bukti baru. `boot_b` dikembalikan ke **flip5**
  (glitch hilang, stabil), Android A aktif.
- **Kesimpulan**: clock/flag/cache cepat sudah habis; sisa Settings/CC adalah biaya draw call
  CoreAnimation + link program di jalur Mesa, bukan GPU/touch/clock. Langkah berikutnya butuh
  cache program/shader atau pengurangan draw, bukan menaikkan rail lagi.

### 2026-12-10 (flip aktif: glitch hilang; sisa stutter buka aplikasi = draw 77 ms)

- **Artefak/uji**: `output/rosemary-flip5-1796881396/`, log `logs/flip5-1796881396.IduYUX/`.
  `fb_flip: two pictures, at 0x7c716000 and 0xc9ec3000`; gambar kedua dialokasikan XNU
  (`kIOMemoryPhysicallyContiguous`), bukan area LK. Pengguna: **glitch garis hilang**.
- **Sisa**: buka aplikasi masih stutter; tutup mulus. Frame trace: draw median 12,0 ms
  (p90 21,7), tetapi ada draw **77,4 ms / 49 draw**, 71,2 ms, 51,1 ms pada transisi; 17% langkah
  frame >16,7 ms, 5% >33 ms. Satu jendela 5 s 238 frame (47/detik), jendela transisi 8,5 s
  127 frame (14/detik). GPU 2–5 ms, jadi bukan GPU/touch.
- **Kesimpulan**: tearing selesai; stutter buka aplikasi adalah biaya draw CPU satu kali saat
  launch (kemungkinan shader/tekstur pertama). Perlu `glslow=2000` pada run buka aplikasi untuk
  menamai call-nya, atau diterima sebagai biaya launch.

### 2026-12-10 (flip layer 1 cocok, tetapi cek ukuran masih memakai base basi)

- **Bukti**: `logs/flip2-1796880152.skta1q/`. Log: `fb_flip: OVL0 reads L0 0 L1 0x7c716000,
  the console's framebuffer is at 0x7c716000: not flipping`. Layer sudah benar; yang gagal
  adalah `scanned + 2*picture > FLIP_LK_FB_BASE + FLIP_LK_FB_SIZE` — base `0x7bd20000` + size
  berakhir di `0x7d4f8000`, hanya ~14,5 MB di atas FB aktif, sedangkan dua gambar ~21,6 MB.
- **Perbaikan**: cek memakai `2*picture <= FLIP_LK_FB_SIZE` dan batas atas
  `scanned + 2*picture <= 0x80000000`, bukan base basi. Log kegagalan sekarang mencetak
  `scanned`, `picture`, base dan size.
- **Cache**: `HakiosMali: BO cache 106 hits, 662 misses, 4 kept` — cache mengenai sebagian,
  tetapi bukan penyebab utama stutter.

### 2026-12-10 (flip menolak: LK memakai layer 1, bukan layer 0)

- **Bukti**: `logs/flip-1796879708.lWdoP4/`. Pengguna: CPU 2002 MHz sudah smooth, tetapi glitch
  buka/tutup tetap ada. Log: `fb_flip: OVL0 reads 0, the console's framebuffer is at
  0x7c716000: not flipping`. Jadi boot args `fb_flip=1` benar, tetapi `flipStart()` hanya
  membaca layer 0 (`0xf40`); LK menaruh framebuffer di **layer 1** (`0xf60`), alamat
  `0x7c716000`.
- **Perbaikan**: `flipStart()` membaca L0 dan L1, memilih yang sama dengan `vinfo.v_physaddr`,
  menyimpan `fFlipLayer`, dan `show()` mem-flip register layer itu. Base check tetap memakai
  `0x7bd20000` sebagai batas bawah dan `0x17e8000` sebagai ukuran; `0x7c716000` masuk.
- **Artefak berikutnya**: kernel baru + `fb_flip=1`; CPU 2002 MHz, GPU 420 MHz/650 mV, cache
  best-fit, touch 1 ms, watcher tetap. Log harus memuat `fb_flip: two pictures, at 0x7c716000
  and ...`; jika masih `not flipping`, lampirkan nilai L0/L1.

### 2026-12-10 (image fb_flip + LK FB base benar; siap diuji)

- **Artefak**: `output/rosemary-flip-1796879708/flip-boot_b.img`, epoch `1796879708`,
  37.746.688 B, SHA-256
  `1ce35452ec0e6daa4b8954d294111c0b199a5ca57d3f9ce928f9fe40489f5dea`. Boot args sekarang
  memuat `fb_flip=1`; kernel `MiniIOMobileFramebuffer.cpp` memakai `FLIP_LK_FB_BASE 0x7bd20000`
  di `xnu/files` **dan** `xnu-src`. CPU 2002 MHz/1,1 V, GPU 420 MHz/650 mV, cache best-fit,
  touch 1 ms dan watcher 120 s tetap.
- **Harapan**: `flipStart()` menerima OVL0 yang membaca LK FB, memetakan gambar kedua, dan
  presenter mem-flip OVL0 alih-alih menyalin 1,93 ms ke gambar yang sedang dipindai. Log harus
  memuat `MiniIOMobileFramebuffer: fb_flip: two pictures, at 0x7bd20000 and ...`; jika yang
  muncul `fb_flip: OVL0 reads ...: not flipping`, base/OVL masih tidak cocok.
- **Sisa**: jika setelah flip masih ada satu garis per ganti frame, itu flip OVL0 yang tidak
  sinkron dengan scan panel (butuh TE/vsync), bukan GPU/CPU.

### 2026-12-10 (CPU 2002 MHz berhasil; glitch = tearing karena `fb_flip` tidak aktif)

- **Bukti**: `logs/cpu2002-1796879281.ndqgW0/`. `cpu clocks: big 2002 MHz, little 1174 MHz`;
  pengguna: buka/tutup aplikasi sudah smooth (tutup mulus; buka ada drop sebentar), tetapi
  scroll masih terasa sama dan setiap gerakan/ganti layar ada **glitch garis**.
- **Angka**: draw median **3,8 ms** (p90 15,9; sebelumnya 10,8/29,1), 4% langkah frame >16,7 ms
  dan 1% >33 ms (sebelumnya 24%/11%), 55–60 fps di gesture; GPU 2,6 ms. Jadi CPU 2002 MHz
  berhasil dan scroll sebenarnya sudah 55–60 fps; sisanya glitch presentasi.
- **Akar glitch**: boot args image-image ini **tidak pernah memuat `fb_flip=1`** —
  `XNU_EXTRA_ARGS` tidak menyertakan `CONFIG_BOOTARGS` (`fb_flip=1 fbfit=3 buttons=2`), jadi
  presenter menyalin frame ke gambar yang sedang dipindai panel; copy 1,93 ms → tearing garis.
  Selain itu `FLIP_LK_FB_BASE` di `MiniIOMobileFramebuffer.cpp` masih `0x7e605000` (nilai DTBO
  basi), padahal OVL0/LK FB terukur `0x7bd20000`; `flipStart()` akan menolak flip.
- **Perbaikan**: `FLIP_LK_FB_BASE` diubah ke `0x7bd20000` di `xnu/files` dan `xnu-src`; image
  berikutnya menambahkan `fb_flip=1` ke boot args. `fbfit`/`buttons` tidak diubah agar layout
  fullscreen tetap.

### 2026-12-10 (CPU big 1084 MHz terukur; image 2002 MHz @ 1,1 V siap)

- **Bukti**: `logs/bocache2-1796878873.sXVWVe/`. `cpu clocks: big 1084 MHz, little 1174 MHz`
  (ARMPLL `0x214`/`0x204`); jadi draw CPU memang berjalan di ~1,08 GHz. Pengguna: scroll dan
  glitch masih sama seperti sebelumnya; tidak ada perbaikan yang terlihat dari cache best-fit.
- **Frame**: 47 fps di satu jendela 5 s, 16 fps di jendela lain; draw 15–34 ms; GPU 2,2–2,9 ms.
  Counter `BO cache` tidak muncul di pmsg (kemungkinan <256 create atau tidak terkirim), jadi
  hit-rate belum terbukti.
- **Keputusan**: naikkan **big cluster** ke 2002 MHz @ 1,100 V di loader, saat big core masih
  mati. Sumber vendor `cpufreq_v1/src/mach/mt6785`: cpu6/7 → VPROC1, ARMPLL_L_CON1 `0x214`,
  L table 2002 MHz @ 1,100 V. Little/CCI tidak diubah.
- **Artefak**: `output/rosemary-cpu2002-1796879281/cpu2002-boot_b.img`, epoch `1796879281`,
  37.746.688 B, SHA-256
  `33e04b53af67f56da4eabc0c76956d273976ef62fe177dc7966bc7962798e0ab`. Kernel/payload sama
  dengan bocache2 (cache best-fit + laporan ARMPLL); GPU tetap 420 MHz/650 mV; loader baru.
- **Fallback**: bila readback VPROC1 atau ARMPLL tidak cocok, loader mengembalikan ELR0 dan CON1
  lama dan XNU tetap boot di 1084 MHz. Jika big cluster gagal saat XNU menyalakannya, watcher
  120 s reset ke fastboot.
- **Uji berikutnya**: boot dan lihat `cpu: big 1084 MHz at ... -> 2002 MHz at 1100 mV` lalu
  `cpu: big now 2002 MHz`; scroll dan buka/tutup aplikasi. Jangan menilai dari satu frame;
  bandingkan median draw dan fps dengan run `1796878873`.

### 2026-12-10 (cache tekstur ukuran-sama tidak kena; laporan ARMPLL salah offset)

- **Bukti**: `logs/bocache-1796878482.O0adLa/`, epoch `1796878482`. Pengguna: glitch dan
  stutter saat tutup aplikasi masih ada, buka aplikasi berikutnya juga stutter, scroll masih
  terasa ~30 Hz meski buka/tutup ~50 fps.
- **Angka**: draw median 10,8 ms (p90 29,1), 24% langkah frame >16,7 ms, 11% >33 ms; satu
  jendela 5 s 191 frame (33/detik), GPU 2,2 ms. Jadi cache BO **ukuran-sama persis tidak kena**
  (tekstur CA bergeser beberapa piksel tiap frame), bukan karena GPU.
- **Kesalahan laporan**: `cpu clocks: big 0 MHz` karena yang dibaca `0x20c/0x21c`, yaitu
  **ARMPLL_*_PWR_CON0**, bukan CON1. `clk-mt6785.c`/`cpufreq_v1`: little `ARMPLL_LL_CON1 0x204`,
  big `ARMPLL_L_CON1 0x214`; itu yang dipakai image berikutnya.
- **Tabel OPP CPU**: big A76 2002 MHz @ 1,100 V (6785T 2050 MHz @ 1,11875 V), little A55
  2000 MHz @ 1,03125 V. Rail VPROC1/2 dan VSRAM_PROC1/2; belum disentuh.

### 2026-12-10 (image cache best-fit + laporan ARMPLL benar; belum ditransfer)

- **Perubahan kernel**: `kPanfrostCreateBO` membulatkan alokasi ke kelas 256 KB dan memakai ulang
  BO cache terkecil yang ≥ ukuran permintaan dalam satu kelas (sampai 8 BO, 256 KB–16 MB).
  Counter `HakiosMali: BO cache N hits, M misses, K kept` ditulis ke pmsg tiap 256 create.
  Laporan `cpu clocks` memakai `0x214` (big) dan `0x204` (little).
- **Artefak**: `output/rosemary-bocache2-1796878873/bocache2-boot_b.img`, epoch `1796878873`,
  37.744.640 B, SHA-256
  `f282346232b721c4a3a691d3fe40d5872f25e806695e803480f1023c2f62690e`; kernel 420 MHz/650 mV,
  touch 1 ms, root.apfs dan watcher tetap.
- **Uji berikutnya**: scroll dan buka/tutup aplikasi; lihat counter cache dan `cpu clocks` di
  pmsg. Jika hit tinggi tetapi stutter tetap, alokasi bukan penyebab dan langkah berikutnya CPU
  2,0 GHz; jika big masih ~1,1 GHz, itu juga alasan kuat untuk menaikkan CPU.

### 2026-12-10 (profil 420 MHz: alokasi tekstur yang membuat stutter)

- **Bukti**: `logs/gls420-1796877884.LYMHGS/`, epoch `1796877884`. Pengguna: scroll masih terasa
  seperti 218 MHz; buka/tutup aplikasi di atas 50 fps tetapi ada jeda ~0,5 detik saat menutup dan
  glitch tipis sesekali.
- **Slow call** (123 unik): `glTexImage2D` **27 call / 423,6 ms (maks 75,9 ms)**,
  `glDrawElements` 59 / 228,4 ms (maks 17,1), `glFlush` 25 / 93,4, `glFenceSync` 6 / 49,5.
  Tekstur yang lambat 542×1202/546×1206 (2,6 MB), 276×606, 141×306, semuanya alokasi kosong
  2,1–6,3 ms. Draw median 10,7 ms (p90 27,1). GPU tetap 2–3 ms.
- **Kesimpulan**: stutter transisi bukan GPU/clock; biaya membuat dan memetakan BO tekstur
  berulang di `kPanfrostCreateBO` (setiap halaman 4 KB dipetakan satu per satu). CPU clock belum
  terukur: baris loader `cpu clocks` tertimpa snapshot watcher, jadi dilaporkan dari kernel.
- **Tabel CPU MT6785** (vendor `cpufreq_v1/src/mach/mt6785/mtk_cpufreq_opp_table.h`):
  big A76 2002 MHz @ 1,100 V (6785T 2050 MHz @ 1,11875 V), little A55 2000 MHz @ 1,03125 V;
  rail VPROC1/2 + VSRAM_PROC1/2 lewat MT6359. Belum ada perubahan CPU rail/clock.

### 2026-12-10 (image BO cache + laporan ARMPLL siap di host; belum ditransfer)

- **Perubahan**: `kPanfrostCreateBO` menyimpan sampai 8 BO biasa berukuran 256 KB–16 MB yang
  ditutup (`kDrmGemClose`) dan memakai ulang BO dengan ukuran sama; isi BO hasil pakai ulang
  tidak dinolkan (sama seperti tekstur GL sebelum ditulis). Ini menargetkan 27 alokasi tekstur
  yang menghabiskan 424 ms. Ditambah `cpu clocks: big/little MHz` read-only dari ARMPLL
  `0x20c/0x21c` ke console dan pmsg.
- **Artefak**: `output/rosemary-bocache-1796878482/bocache-boot_b.img`, epoch `1796878482`,
  **37.746.688 B**, SHA-256
  `bfbb9390d9c985c47009339086701ec28eb7cf904368d036f1a998798a9ef6a5`; loader `-Werror`,
  boot v2/page 2048, komponen Android tetap. Kernel 420 MHz/650 mV, touch dan root.apfs sama.
- **Uji berikutnya**: fokus buka/tutup aplikasi (jeda 0,5 detik) dan apakah glitch berubah;
  catat `cpu clocks` dari pmsg. Jika big masih ~1,1 GHz, langkah CPU 2,0 GHz baru masuk akal;
  jika tekstur tetap lambat, cache perlu ukuran terdekat/LRU, bukan sama persis.

### 2026-12-10 (420 MHz @ 650 mV berjalan: GPU lega, draw CPU yang membatasi)

- **Bukti**: `logs/mali420-1796877409.nnNuQS/`, epoch `1796877409` cocok. Pengguna: semua tes
  aman, tetapi animasi masih terasa seperti 218 MHz. **Rail berhasil**: `VGPU 575000 -> 650000 uV`,
  VOSEL `0x1c -> 0x28`, readback stabil; **MFGPLL 420.010 MHz**, `mfg_sel 1`, dua job
  `0xc0ffee01` lulus, step 6/6.
- **Efek**: GPU sibuk turun dari 25,8 ms menjadi **median 2,8 ms** per frame (p90 10,1 ms);
  job fragment 632 µs (sebelumnya 1.161 µs); `GPU busy 49% of 5 s`. Touch tetap 917 post,
  0 error I²C.
- **Sisa bottleneck**: draw CPU **median 11,2 ms, p90 30,6 ms**; 29% langkah frame >16,7 ms,
  12% >33 ms; satu jendela 5 s mencatat 218 frame (43/detik). MiniIO: 2,1 ms di driver,
  **1,7 ms menunggu GPU**, 10,8 ms menunggu refresh berikutnya. Jadi clock GPU bukan lagi
  masalah utama; biaya draw/tekstur di jalur Mesa/CoreAnimation yang sekarang menahan 60 fps.
- **Pengamatan**: pola 218 vs 420 terasa sama karena frame time didominasi CPU draw, bukan GPU.
  Jangan naikkan clock GPU lagi sebelum draw-nya turun.

### 2026-12-10 (image profil 420 MHz + clock CPU siap di host; belum ditransfer)

- **Artefak**: `output/rosemary-420gls-1796877884/gls420-boot_b.img`, epoch `1796877884`,
  37.744.640 B, SHA-256
  `69c8986f3484199011a70b7bf02a036275d2ae9f53c1e26e89bbb0a8b5d1a7b8`; `SHA256SUMS` lulus.
  Kernel/payload 420 MHz tidak berubah; hanya loader/epoch yang baru: boot-arg `glslow=2000`
  (call OpenGL ≥2 ms) dan satu baris **read-only** `cpu clocks: big N MHz, little M MHz` dari
  ARMPLL `0x20c/0x21c`.
- **Tujuan**: lihat apakah draw 11–31 ms didominasi alokasi tekstur (`glTexImage2D`/
  `glDeleteTextures`), draw call, atau flush; dan berapa clock big/little yang ditinggalkan LK
  (kernel ini tidak punya CPU DVFS). Jangan ubah touch/rail/parser.
- **Uji berikutnya**: tulis `boot_b`, verifikasi hash, aktifkan B; scroll dan swipe seperti biasa;
  simpan kedua pstore sebelum reboot. `cpu clocks` ada di console-ramoops awal; `tl: slow`
  dirangkum per nama/frame.

### 2026-12-10 (image 420 MHz @ 650 mV siap di host; jalur tulis VGPU ditambahkan)

- **Kode**: WACS2 sekarang punya jalur tulis (`mtk6785_wacs2_write`,
  `hakios_mtk6785_pmic_write`) dengan format perintah yang sama seperti `pwrap_hal.c`
  (`bit 31`, word address `adr >> 1` di bit 16–30, data 16-bit). Mali memakai boot-arg
  **`mali_volt=<mV>`** sebagai izin eksplisit; tanpa itu rail tetap read-only.
- **Urutan**: pilih OPP dari `mali_mhz` saja, hitung tegangan tabel
  (`875000 − idx·6250` µV), tolak bila di atas `mali_volt`; baca `BUCK_VGPU11_ELR0` `0x15ac`,
  tulis VOSEL (`mask 0x7f`) sambil mempertahankan bit lain, lalu tunggu hingga 20×1 ms sampai
  `mtk6785_vgpu_uv()` membaca stabil ≥ tegangan target. Gagal → tulis balik VOSEL lama dan
  crystal. Jalur PLL/mux yang sudah ada tetap; kegagalan PLL juga memulihkan VOSEL.
- **Batas**: `VGPU_RAISE_MAX_UV` 900 mV (vendor `VGPU_MAX_VOLT` 950 mV); target pertama
  OPP 36 = 420 MHz @ 650 mV. VSRAM_GPU tidak disentuh (tabel vendor memakai 850 mV tetap untuk
  entri ≥20; rail itu tidak diekspos MT6359 di tree ini).
- **Validasi host**: suite MT6785 lulus dengan tes baru untuk perintah tulis WACS2
  (`0x8ad60028` untuk `0x15ac = 40`) dan selector VOSEL; objek Mali/PMIC/WACS2 dikompilasi tanpa
  warning; kernel 14.855.680 B, simbol `hakios_mtk6785_pmic_write`, `mtk6785_wacs2_write`,
  `mtk6785_vgpu_vosel` ada.
- **Artefak**: `output/rosemary-420mhz-1796877409/mali420-boot_b.img`, epoch `1796877409`,
  37.744.640 B, SHA-256
  `016b618ef534f299dce79390b70d2be92773c657bb8d448eb933fb8f6fca8744`; `SHA256SUMS` lulus.
  Boot-args memuat `mali=1 mali_mhz=420 mali_volt=650`; touch 1 ms, `tl:a` terbatas, payload
  system/ramdisk dan watcher tetap.
- **Uji berikutnya**: tulis `boot_b`, verifikasi hash, aktifkan B. Log yang harus muncul:
  `mali: rail: VGPU 575000 -> 650000 uV`, `mali: rail: VGPU now 650000 uV`,
  `mali: clock: OPP 36 = 420000 kHz`, `MFGPLL ABIST …`, `mali: mfgpll selected`, lalu
  `mfg_sel 1`, step 6/6 dan dua job `0xc0ffee01`. Jika rail/PLL gagal, log menyebutnya dan GPU
  kembali ke crystal; jika HP reset, watcher → fastboot, pulihkan slot A seperti biasa.

### 2026-12-10 (profil GLES: GPU 218 MHz yang membatasi, 20–40 fps)

- **Bukti**: `logs/gls-1796876757.TMpy1m/`, epoch `1796876757`. Pengguna: semua tes mulus,
  tetapi animasi/scroll masih terasa **20–30 fps**, bukan 60. Touch tidak berubah.
- **Slow call** (92 unik, jendela trace 117,3–129,6 s): `glDrawElements` 51 call / 395 ms
  (maks 62,4 ms), `glTexImage2D` 16 / 237 ms (maks 64,7 ms), `glFlush` 16 / 108 ms
  (maks 28,1 ms), `glDeleteTextures` 5 / 62 ms (maks 29,8 ms), `glFenceSync` 1 / 21,7 ms.
  Tekstur yang lambat 58×58 sampai 546×1206, sebagian besar alokasi kosong 2,5–7,5 ms.
- **Bottleneck**: GPU sibuk (`ready − swap`) median **25,8 ms**, p90 **43,7 ms**, maks 57,0 ms;
  **221 dari 327 frame >16,7 ms**. Draw CPU median 12,3 ms (p90 28,4) — sekunder. Bahkan dengan
  draw CPU nol, 25,8 ms/frame berarti plafon ~39 fps. Jadi 60 fps tidak mungkin di 218,4 MHz
  dengan beban komposit 1080×2400 ini.
- **OPP vendor** (`mtk_gpufreq_core.h`): 420 MHz = OPP 36 @ 650 mV; 520 MHz = OPP 32 @ 675 mV;
  595 MHz = OPP 29 @ 693,75 mV; 900 MHz = OPP 0 @ 875 mV. VGPU sekarang **575 mV**, dibaca
  read-only; semua OPP di atas 218 MHz butuh menaikkan rail. `BUCK_VGPU11_VOSEL` adalah
  `MT6359_BUCK_VGPU11_ELR0` `0x15ac` (mask `0x7f`, shift 0), ditulis lewat WACS2 seperti
  `pwrap_hal.c`; belum ada kode tulis di driver ini.
- **Klarifikasi 420 MHz sebelumnya**: image `mali_mhz=420` **tidak gagal boot**; driver menolak
  karena VGPU 575 mV lebih rendah dari OPP terendah (270 MHz butuh 612,5 mV), lalu berjalan di
  crystal **26 MHz**. Karena UI jadi sangat lambat, pengguna membacanya sebagai tidak boot.
  Memaksa PLL pada 575 mV berarti undervolt di luar tabel vendor; karena itu rail harus dinaikkan.
- **DVFS**: Android memakai `mtk_gpufreq_core.c` untuk menggeser OPP sesuai beban; driver XNU ini
  memilih satu clock saat boot dan tidak pernah mengubahnya. Governor beban (26/218/420 MHz)
  belum ada; langkah pertama adalah satu OPP tetap yang stabil.

### 2026-12-10 (image profil GLES siap di host; belum ditransfer)

- **Artefak**: `output/rosemary-ft5452-gls-1796876757/gls-boot_b.img`, epoch `1796876757`,
  37.744.640 B, SHA-256
  `bc53158de3c1b7866d951dba5a1839bd76932f81ab9e98b3e86c79e28f7f6b9a`; `SHA256SUMS` lulus.
  Hanya loader/epoch yang berubah: boot-arg `glslow=2000` menambahkan `tl: slow NAME US at US`
  untuk call OpenGL ES ≥2 ms. Kernel dan payload XNUP byte-identik dengan run `1796876318`;
  touch 1 ms, parser, trace `tl: a` yang dibatasi, dan watcher tetap.
- **Sifat**: profiling saja — `now_us()` di setiap call GL menambah overhead, jadi pacing run ini
  bukan angka performa. Tujuannya menemukan call mana yang menyumbang draw 16–95 ms; bila biaya
  tersebar rata di 68 draw, langkah berikutnya efisiensi per-draw Mesa/panfrost, bukan touch.
- **Uji berikutnya**: ulangi scroll dan swipe transisi; simpan kedua pstore sebelum reboot.
  `glslow` tidak mengubah hasil sentuhan, jadi 10/10 swipe harus tetap.

### 2026-12-10 (trace dibatasi: transisi aman, sisa delay = render)

- **Bukti**: `logs/trace-1796876318.3L6iu4/`, epoch `1796876318` cocok. `console-ramoops`
  261.247 B, `pmsg-ramoops-0` 11.037 B; watcher menyimpan 10.972 B `host_keep`, tanpa drop.
- **Hasil pengguna**: scroll aman, 10/10 swipe aman, dan **swipe tepat setelah buka/tutup
  aplikasi (tes 3 dan 4) juga aman**. Jeda ~1 detik yang sebelumnya muncul tidak lagi terlihat
  pada run ini. Perubahan dari run sebelumnya hanya trace `tl: a` yang dibatasi, jadi
  kecurigaan kuat tertuju pada ~1.800 write syscall/detik dari trace yang membanjiri main thread
  (belum dibuktikan sebagai satu-satunya penyebab).
- **Touch**: ringkasan terakhir (127,652 s) mencatat 93.128 poll, 2.442 sampel low, 5.085 baca,
  **0 error I²C**, **1.536 post** (`50 DOWN`, `50 UP`), jeda poll maksimum 9,679 ms, transfer
  maksimum 3,221 ms, capped 4, mismatch 0. Di jendela trace yang tersisa: 164 post, 14 gesture,
  median 11 `MOVE` per gesture. `post → dibaca userland` median **0,06 ms**, `post → dikirim`
  median **0,70 ms**, p90 2,68 ms, maksimum 84,7 ms (5 sampel >50 ms saat frame berat).
- **Render**: 297 frame di jendela trace, median **68 draw/frame** (p90 102, maks 197), draw
  median **16,0 ms** (p90 30,5 ms, maks 95,5 ms). Draw naik dengan jumlah draw: <45 draw → 5,9 ms;
  70–100 draw → 25,5 ms; 100–200 draw → 25–50 ms. Dari 308 langkah frame, **44% >16,7 ms** dan
  **8% >33 ms**; 157 dari 342 jeda presentasi >18 ms. Frame paling lambat 95,5 ms dengan 189
  draw. Jadi sisa delay bukan touch: biaya per draw call di jalur GLES/Mesa.
- **Berikutnya**: profil `glslow=2000` untuk melihat call OpenGL mana yang >2 ms; jangan ubah
  parser, polling, atau rail. EINT tetap kandidat pembersihan latency ~1 ms, tetapi bukan
  penyebab utama scroll.

### 2026-12-10 (image trace transisi siap di host; belum ditransfer)

- **Artefak**: `output/rosemary-ft5452-trace-1796876318/trace-boot_b.img`, epoch `1796876318`,
  37.744.640 B, SHA-256
  `d2af4a60271ae92fd8c7b4ebd3067f40d07bb8506a2993a9ccdfee293566fa7d`; semua entri
  `SHA256SUMS` lulus. Perubahan dari run 1 ms hanya epoch dan `root.apfs` dengan trace
  `tl: a` yang dibatasi; kernel, `flashboot.apfs`, parser, `touch_poll_us=1000`, panel native,
  zero-copy, dan watcher tetap.
- **Validasi**: loader lama direproduksi byte-per-byte; loader baru lulus `-Werror`. `root.apfs`
  lolos `apfsck -cw` dan dibaca balik `apfs-tool` 101 entri; hanya `libhakios.sb.dylib` berbeda.
  Boot v2/page 2048 dan komponen Android tidak berubah; entri XNUP kernel/system/kernel.ver
  identik, hanya `ramdisk` (root.apfs) yang baru.
- **Uji berikutnya**: ulangi scroll yang lambat dan, yang penting, **swipe tepat setelah pindah
  aplikasi tanpa menunggu**, supaya jendela ~1 detik terekam. Simpan kedua pstore sebelum reboot
  berikutnya. Bandingkan `tl: p` (driver memposting) dengan `tl: i` (userland membaca) dan
  `tl: g/s/v` (frame); `tl: a` hanya muncul untuk turn lambat.

### 2026-12-10 (FT5452 diagnostik: `MOVE` jarang tercatat, reset ke fastboot)

- **Bukti**: `logs/ft5452-diag218-1796874929.zDE8YJ/`, epoch `1796874929` cocok di boot-args dan
  pmsg. `console-ramoops` 261.247 B (`2991a3a4…`), `pmsg-ramoops-0` 11.569 B (`d0195bd5…`);
  watcher menyimpan 11.504 B `host_keep`, tanpa drop. Pengguna melihat swipe kiri/kanan sering
  tidak masuk kecuali ditahan, tap Settings masuk terlambat, dan swipe keluar aplikasi kadang
  perlu diulang. Jumlah/timestamp percobaan fisik tidak dicatat, jadi tidak ada hit rate per swipe.
- **Touch**: ringkasan terakhir (127,839 s) mencatat 25.497 poll, 458 kali GPIO1 terbaca low,
  556 baca dengan 0 error I²C, dan 124 event (`48 DOWN`, `47 UP`, `29 MOVE`). Jeda poll maksimum
  11,705 ms (termasuk drain); 64 sampel tepi yang disimpan punya median transfer 1,773 ms.
  Selain delapan `bad_count` awal, ada dua kelompok empat `header=0 active=1`, yang ditolak
  Android vendor juga. Tidak ada reject mismatch count positif yang tercatat.
- **Jejak akhir**: satu kontak mencatat hanya satu `MOVE`, 743,426 ms setelah `DOWN`; `UP`
  tercatat 1.581,187 ms setelah `DOWN`. Keempat event dengan pasangan `tl: p/i` sampai ke HID
  dalam 0,269–4,944 ms setelah diposting. Ini bukan pengukuran kapan jari mulai bergerak.
  `tools/frames.py` merangkai 87 frame di dua segmen akhir (~55–58 fps saat bergerak;
  6 dari 85 jeda >18 ms, 0 >34,5 ms), bukan pacing Settings → Home. Mali tetap parent 3;
  kedua job `0xc0ffee01` lulus.
- **Reset**: `=== end of watcher snapshot ===` menunjukkan timeout watcher, bukan guarded
  return. HP masuk fastboot, lalu pengguna menjalankan `set_active a` dan reboot. Capture Android
  membuktikan `_a`, boot selesai `1`, current/active `0/0` sesudah pemulihan manual.
- **Pembanding yang dipilih**: ubah hanya interval sampling GPIO1 (`touch_poll_us=4000` → `1000`)
  dengan epoch baru; pertahankan kernel/payload, parser ketat, clock, dan watcher yang sama.
  Interval 2000 tidak dipakai karena satu pembacaan I²C report sudah 1,77 ms, jadi 2 ms masih
  menyisakan lubang lebar. Bandingkan swipe pendek yang dihitung dan jumlah/jeda `MOVE`. Polling
  level bisa melewatkan tepi falling yang ditangkap EINT vendor, tetapi log ini tidak mengukur
  pulsa listrik. Guarded return dan replay tetap tes terpisah.

### 2026-12-10 (image pembanding GPIO1 1 ms siap di host; belum ditransfer)

- **Artefak**: `output/rosemary-ft5452-gpio1ms-1796875700/gpio1ms-boot_b.img`, epoch
  `1796875700`, 37.744.640 B, SHA-256
  `e7dfa35300ffc4a95379fd8e74c10a0e11fe37e717f5240344764c98318ca7de`. Semua entri
  `SHA256SUMS` lulus. Satu variabel berubah dari run `1796874929`: `touch_poll_us` 4000 → 1000.
  Kernel, payload XNUP, parser ketat, panel native, zero-copy, dan watcher 120 s tetap; epoch di
  boot-args dan loader juga baru.
- **Validasi host**: loader lama direproduksi byte-per-byte, loader baru lulus `-Werror`; boot v2 /
  page 2048, komponen Android dan payload XNUP tidak berubah, header ID benar. `strings` loader
  memuat `epoch=1796875700 ... touch_poll_us=1000 ... touch_lat=1`.
- **Pembanding Android**: di Android A (FT5452 = `/dev/input/event3`, nama `fts_ts`), `getevent
  -lt` bisa dijalankan tanpa root dan mencatat timestamp tiap event. Swipe yang sama di Android
  memberi hitungan `MOVE`/detik sebagai pembanding; ini mengukur jalur Android, bukan XNU.
- **Uji berikutnya**: pengguna menulis hanya `boot_b`, verifikasi hash tepat 37.744.640 B sebelum
  mengaktifkan B, lalu melakukan swipe pendek yang dihitung tanpa ditahan. Simpan kedua pstore
  sebelum reboot berikutnya; hitung `DOWN`/`MOVE`/`UP` dan jeda `DOWN` → `MOVE` pertama, lalu
  bandingkan dengan `1796874929`. Jika 1 ms masih menghilangkan gerakan, polling level tidak
  memadai dan langkah berikutnya adalah EINT falling-edge GPIO1, bukan pelonggaran parser.

### 2026-12-10 (image diagnostik FT5452 218 MHz lolos verifikasi host)

- **Artefak**: `output/rosemary-ft5452-diag218-1796874929/ft5452-diag218-boot_b.img`,
  epoch `1796874929`, 37.744.640 B, SHA-256
  `3f3d94978455f18b83f2cb92c78bf773a53bcb652c347d6b6b794631ad79c35d`. Semua entri
  `SHA256SUMS` lulus; boot v2/page 2048, komponen Android dan entri XNUP selain kernel tetap sama.
  Belum ditransfer atau dijalankan di HP.
- **Diagnostik saja**: `touch_lat=1` mencatat ringkasan tiap 5 s (poll, GPIO1 terbaca low, I²C,
  alasan reject, event, dan jeda maksimum) serta sampel timestamp down/up dan reject count.
  Catatan ber-epoch disalin ke `pmsg-ramoops-0` jika watcher mencapai simpan akhir. Ini mengukur
  sampel GPIO software, bukan lebar pulsa listrik. Parser ketat, polling GPIO 4 ms, native
  1080×2400, `mainpll_d5` yang diminta, dan zero-copy tetap. Watcher 120 s; guarded return dan
  replay belum aktif.
- **Validasi host**: suite MT6785 (termasuk ASan/UBSan), loader policy, replay core, dan config
  rosemary lulus. XNU arm64 ter-link dengan kegagalan pemeriksaan symbol-set kext bawaan yang
  sudah dikenal; loader lulus `-Werror`.
- **Uji berikutnya**: pengguna menulis hanya `boot_b` dari Android A dan verifikasi SHA-256 tepat
  sepanjang image sebelum mengaktifkan B. Catat jumlah tap dan usap saat Home/Settings tampil,
  lalu simpan kedua pstore sebelum reboot berikutnya dan konfirmasi apakah Android A kembali
  otomatis (`_a`, boot selesai `1`, current/active `0/0`).

### 2026-12-10 (uji touch 120 s: tap memburuk, Android A kembali otomatis sekali)

- **Bukti**: pengguna cocokkan SHA-256 `boot_b`, lalu simpan log epoch `1796873810` di
  `logs/touch218-1796873810.tJk32s/`. `console-ramoops` 261.244 B, SHA-256
  `30cca18f2ac4120b2261b39a5ac6b8582d061b0b56bf8956e754e299625c78ec`; `pmsg-ramoops-0`
  259 B, SHA-256 `74b1392314e7e44d4694418948f270624fa9bf101fd54005e2e1fd8fed23521a`.
  Akhir snapshot watcher dan `host_keep` tercatat; pengguna konfirmasi Android A kembali sendiri
  (`_a`, `sys.boot_completed=1`, current/active `0/0`). Itu satu keberhasilan timeout watcher,
  bukan bukti guarded return atau bahwa LK selalu memilih A.
- **Touch**: pengguna melaporkan delay parah dan beberapa tap tidak merespons dibanding build
  sebelumnya. Delapan `00 ff ff ff ff ff ff ff -> -1` muncul saat startup, bukan dari tap uji.
  Offset report 63 byte cocok dengan `FT3518/focaltech_core.{c,h}` di `lineage-23.0`; byte ekstra
  di log lama adalah command I²C. Vendor menolak kontak aktif saat header nol, tetapi tidak
  mewajibkan persamaan jumlah kontak aktif saat header positif. Ini dan risiko melewatkan pulsa
  GPIO1 adalah hipotesis terpisah; log ini belum menguji keduanya.
- **Render**: parent 3, kedua job `0xc0ffee01` lulus. Ada proses `Preferences`; satu jendela log
  mencatat 189 frame dalam 5.004 ms, rata-rata tunggu GPU 10,119 ms, 85 swap lewat satu refresh,
  dan beban GPU 78% dalam 5 s. Ini menunjukkan delay render, bukan bukti hilangnya tap atau
  pengukuran Settings → Home. Tanpa `touch_lat=1`, `tools/frames.py` menghasilkan nol gesture.

### 2026-12-10 (image uji touch 120 s siap di host; belum ditransfer)

- **Artefak**: `output/rosemary-touch218-1796873810/touch218-boot_b.img`, epoch `1796873810`,
  37.742.592 B, SHA-256 `b70a673d8bd6e078769e2c23f5edb689d608e2fc05df23822bc5a01f9a503c62`.
  Hanya deadline watcher (60 → 120 s) dan epoch yang berubah dari audit `1796872153`. Payload XNUP
  dan kernel identik: nominal 218,4 MHz diminta, native 1080×2400, polling 4 ms, zero-copy, dan
  tiga probe yang sama. Snapshot 1 s dan trace tetap aktif, return XNU dan guarded return tetap off.
- **Validasi host**: loader lama dan image audit berhasil direproduksi byte-per-byte. Loader baru
  ARM64 lulus `-Werror`; header boot v2/page 2048, ID, Android Image/ramdisk/DTB/FDT, dan payload
  diverifikasi. `unpack_bootimg` dan kedua `SHA256SUMS` lulus; image audit tidak berubah.
- **Uji berikutnya**: pengguna menjalankan sendiri lewat USB di unit `D6K7PZ9HNNT8TCBU`, dari
  Android A. Tulis hanya `boot_b`, verifikasi hash atas 37.742.592 B sebelum mengaktifkan B, lalu
  coba tap/scroll ketika Home tampil. Simpan kedua pstore dan catat apakah Android A kembali
  otomatis atau manual. Image ini tidak memperbaiki jalur pulang dan belum mengukur pacing.

### 2026-12-10 (smoke audit 218 MHz sampai SpringBoard; kembali ke Android A manual)

- **Transfer**: pengguna menulis hanya `boot_b` via USB dan memverifikasi SHA-256 tepat sepanjang
  37.742.592 B. Sebelum aktivasi, Android melaporkan `_a`, boot selesai `1`, current/active `0/0`.
  `console-ramoops` memuat loader dan boot-args dengan epoch `1796872153`. Marker lama `0x4e52584e`
  diabaikan sebagai bukan milik image ini; loader lanjut boot XNU pada run yang tersimpan.
- **Boot/UI**: `xnusys` ditemukan read-only di LUN 2; Darwin + kedua cryptex termount, `45 checks,
  0 failed`. Framebuffer native `1080×2400` (4320 B/baris), GLES zero-copy menggambar in place, dan
  backboardd mencatat SpringBoard selesai startup. Pengguna melihat UI sekitar 3 s tanpa sempat tap.
  VGPU 575 mV stabil; kedua log mencatat `mfg_sel` parent 3 (`mainpll_d5`, nominal 218,4 MHz).
  Dua job `0xc0ffee01` (identity dan page table GPU) lulus, `MMU fault 0`, step 6/6.
- **Touch/power**: AXI tetap `0x502` dan I²C5 profil HS `0x8085`. FT5452 teridentifikasi setelah
  verifikasi CRC VTP LDO2, AP-DMA membaca report dan worker memulai polling 4 ms. Delapan sampel
  awal yang dicetak `00 ff ff ff ff ff ff ff` ditolak; belum ada bukti frame tap valid atau pulsa
  EINT terbaca. BATON melaporkan `present`; MT6360 rev 3 membaca `CHG_EN 1`, `CHG_STAT progress`,
  `PWR_RDY 1`. Ini status baca-saja, bukan persentase atau integrasi dengan power source Darwin;
  pengguna melihat ikon baterai merah. CONNSYS teramati off dan terproteksi, radio tidak diprobe.
- **Reset/pemulihan**: `host_keep: 196 bytes into pmsg` dan `=== end of watcher snapshot ===`
  membuktikan jalur timeout watcher 60 s mencapai `watcher_finish()`, bukan return XNU. Tidak ada
  panic XNU dalam snapshot. Setelah logo Redmi perangkat masuk fastboot; alasan LK belum diketahui.
  Pengguna memulihkan Android A manual. Capture ADB mengonfirmasi `_a` dan current/active `0/0`;
  `sys.boot_completed` awalnya kosong, lalu `1` pada pemeriksaan lanjutan. Return otomatis belum lulus.
- **Bukti**: `logs/audit218-1796872153.1jadxZ/`: `console-ramoops` 261.244 B, SHA-256
  `9e4956bea3a17ebd95155dac6753c0f72490a7a4378cb7b409a80e38cacee90f`; `pmsg-ramoops-0`
  259 B, SHA-256 `74b1392314e7e44d4694418948f270624fa9bf101fd54005e2e1fd8fed23521a`.
- **Berikutnya**: untuk uji tap, gunakan image terpisah dengan epoch baru, clock tetap 218 MHz,
  dan watcher lebih panjang (mis. 120 s). Guarded return
  diuji terpisah; butuh log `XNU returned; resetting through LK` dan Android A tanpa pemulihan manual.
  Jangan menyimpulkan pacing Settings → Home dari frame startup.

### 2026-12-10 (audit MT6785 lolos host; persiapan image smoke 218 MHz)

- **Acuan audit**: `android_kernel_xiaomi_mt6785` `lineage-23.0` (4.14), commit
  `a5f47f1ec6ca9f35345454ed7dd42e9882eafc91`; file di `/tmp/opencode/mt6785-lineage23.5bBoHXnZ/`.
  FT5452 sekarang memvalidasi frame sebelum mengirim event, menangani `UP` terminal, dan
  menormalisasi ke seluruh panel. IRQ GPIO1 memakai DIR_CLR, reset GPIO2 mengisi DOUT dulu,
  dan parent AXI bawaan tidak diganti. Polling 4 ms dengan blok scheduler dan drain terbatas
  belum membuktikan bahwa pulsa EINT terlihat setelah GPIO dikoreksi.
- **I²C/PMIC**: error mengalahkan completion; RX DMA tidak disalin sebelum kanal idle. Reset
  controller/kanal yang gagal menghentikan worker dan melepas kontak aktif. I²C0 tetap 400 kHz;
  I²C5 memakai profil HS terpisah, VTP tidak diganti, perubahan byte diperiksa lewat CRC dan
  readback. WACS2 baca-saja dibagi antara keys, BATON, dan Mali. `mtk_battery_probe=1` mengekspos
  `kern.hakios.mtk6785_battery_present` (`-1/0/1` = tidak diketahui/absen/hadir). Probe MT6360
  charger dan CONNSYS hanya membaca status, tidak menjalankan subsistem. UFS tetap read-only.
- **Baseline perangkat, sebelum audit ini**: `logs/interaction-20261209-w218/` (`1796819278`)
  mencatat parent 3, display native, polling 4 ms, dua job `0xc0ffee01`, fragment startup
  2.542 µs/job dan GPU wait 1.920 µs/frame. `logs/interaction-20261209-w420/` (`1796819284`)
  mencatat VGPU 575 mV, tidak ada OPP yang sesuai, dua job lulus **pada 26 MHz**, fragment
  20.912 µs/job dan GPU wait 40.994 µs/frame. Ini bukan FPS interaksi. Percobaan diagnostik
  `1796822198` kembali ke fastboot, lalu Android A dipulihkan; kedua file pstore identik dengan
  w420. Stale `MARK_RUNNING` → `rescue_log()` dugaan, bukan penyebab terbukti.
- **Validasi host**: `tools/mt6785-test/run.sh` (juga ASan/UBSan), `tools/mtk-loader-test/run.sh`,
  `tools/touch-replay-test/run.sh` (core saja), `tools/hakios-device.py check rosemary`,
  `make rosemary_defconfig`, `make config`, dan `git diff --check` lulus. Kernel arm64 ter-link
  dengan touch/PMIC/CONNSYS/Mali; hanya pemeriksaan symbol-set kext bawaan yang gagal.
  Loader rosemary ARM64 lulus `-Werror`; jalur `XNU_RETURN_VIA_WATCHER=1` juga lolos cek sintaks.
- **Artefak baru**: `output/rosemary-audit218-1796872153/audit218-boot_b.img`, 37.742.592 B,
  SHA-256 `9f7d5127cef16501cc5ecd99755e9e794d0e70070f2670109c386a043b385566`.
  Kernel 14.855.400 B, SHA-256 `5fb78f918ca74195c0574ac3ab2f448e320b1cf0485d660d48bda7605b01c7dd`.
  `manifest.txt` dan `SHA256SUMS` di folder yang sama merekam konfigurasi, header v2/page 2048,
  kecocokan ramdisk/DTB/FDT Android, dan penyematan payload. Image meminta `mali_mhz=218`,
  native `1080×2400`, `touch_poll_us=4000`, zero-copy, dan ketiga probe. `TRACE_TAGS=1`, watcher
  60 s, snapshot 1 s, `XNU_RETURN_AFTER=0`, guarded return off. Artefak pra-audit epoch
  `1796870991` tetap terpisah dan tidak berubah.
- **Rencana sebelum uji**: Saat entri ini dibuat, ADB dan fastboot belum melihat HP. Hanya uji
  unit `D6K7PZ9HNNT8TCBU` dari Android A: tulis `boot_b` lewat `adb shell -T` + root `dd`
  `conv=fsync,notrunc`, verifikasi hash tepat sepanjang image sebelum `bootctl set-active-boot-slot 1`.
  Cocokkan epoch loader/kernel, clock yang terpilih, kedua job Mali, touch dan probe di
  `console-ramoops` serta `pmsg-ramoops-0`. Konfirmasi Android A (`_a`, current/active 0,
  `sys.boot_completed=1`); pulihkan lewat `bootctl` atau `fastboot set_active a` bila perlu.
  Uji guarded return terpisah dengan epoch baru dan syarat log `XNU returned; resetting through LK`
  **serta** konfirmasi Android A. Jangan uji 420/900 MHz di putaran ini. Replay/pacing masih ditunda;
  tunggu Home terbuka dan `com.apple.Preferences` benar-benar foreground, lalu tutup dengan `button home`.

### 2026-12-09 (218 MHz HIJAU: `mfg_sel` → mainpll_d5, GPU 8×, ~60 fps)

- **Jalur mux saja terbukti**: `mali_mhz=218` (≤218 → parent 3 `mainpll_d5`, **tanpa PLL**) pada image
  `eef94798…` (watcher-only). Log `console-ramoops` + `pmsg-ramoops-0`:
  `mali: clock: mainpll_d5 only (no PLL)`, `mali: mfg_sel -> 3`,
  `mali: mfg_sel 3 taken (CLK_CFG_3 0x30d00)`, lalu dua job GPU `0xc0ffee01` sukses,
  `came up to step 6 of 6`.
- **Performa**: `fragment 10 jobs 27 ms (2748 us each)` (sebelumnya 22.051 µs → **8×**);
  display `4 frames in 46133 ms, 12836 us each in the driver, after 2764 us waiting for the GPU`
  (sebelumnya menunggu GPU 43.727 µs → **16×**); frame CA 2,5–10,2 ms; `0 SIGSEGV`, `0 invalid
  dmabuf`, SpringBoard 148 baris. Perkiraan ~15,6 ms/frame saat aktif ≈ **64 fps**.
- **Jejak host_keep** (`kern.hakios.host_keep` → watcher `save_host_keep` → `pmsg-ramoops-0`)
  terbukti: 128 byte, 4 baris clock, bahkan saat console-ramoops basi. `mali_mfg_mux()` sekarang
  menulis `mali: mfg_sel -> N` / `mali: mfg_sel N taken` ke host_keep.
- **Jalur return `xnu_returned()` → `chain_android()` MENGGANTUNG di rosemary** (layar hitam; watcher
  melihat `xnu_back` lalu parkir). Image tanpa clock pun kena. Untuk sementara **pakai watcher-only**
  (`-DXNU_RETURN_AFTER='"0"' -DXNU_WATCH_SECONDS=60`) — watcher yang menyimpan log (console + pmsg)
  lalu `psci_system_reset()`. Uji 420/900 PLL harus lewat resep ini juga.
- **Sesi panjang 218 MHz** (tanpa timer): `xnu-long218-boot_b.img` sha `e0668a1b…`, boot args
  `… mali=1 mali_mhz=218 gl=1 glenv=HAKIOS_EGL_IMAGE=1`, `XNU_WATCH_SECONDS=0`, `RETURN_AFTER=0`;
  UI bertahan sampai reboot manual (Power+VolDown → fastboot → set slot a).
- **Bug touch ditemukan dari laporan pengguna**: wiggle ikon 60 fps (render/display sehat) tetapi
  drag/pencet "nyandet". Penyebab: `hakios.mtk6785_touch.c` memetakan finger ke band **750×1624 di
  (165,388)** (sisa config `fbfit=3`), padahal UI berjalan **fullscreen 1125×2436**; pointer jadi
  melar dan terjepit di tepi. Fix: normalisasi ke **seluruh panel 1080×2400** (`0..65535`) — gambar
  fullscreen, jadi tempat finger = tempat pointer. Kernel/objek dicek (`cmp #0x437`). Image sesi
  panjang dengan touch fix: `xnu-long218t-boot_b.img` sha `ff6100ee…`; image PLL watcher-only baru:
  420 `8fa489d6…`, 900 `c465d783…`.
- **Ghost touch**: driver mem-parse **10 slot** tanpa membaca jumlah jari; slot di luar `count` berisi
  byte yang bukan laporan → terkirim sebagai sentuhan. Vendor (`focaltech_core.h`
  `FTS_TOUCH_POINT_NUM=2`, data mulai `buffer[1]`) → `count = buffer[3] & 0x0f`; sekarang hanya
  `count` slot yang di-parse. Polling touch juga bisa dipercepat lewat `touch_poll_us` (uji 4000 µs).
  Image sesi panjang: `xnu-long218g-boot_b.img` sha `98e90595…` (218 MHz, fullscreen, mapping +
  ghost fix, poll 4 ms).
- **Scroll saat jari diam**: chip FT5452 bergetar ±1–2 px; driver meneruskan tiap CONTACT sebagai
  MOVE sehingga window server melihat gerakan. Fix: **jitter threshold 2 px** (`JITTER_PX`) pada
  koordinat panel mentah — MOVE hanya dikirim bila |dx| atau |dy| > 2 px. Image native 1080×2400
  (copy 1:1 `memcpy`, bukan scaling) + ghost/jitter + poll 4 ms: `xnu-long218j-boot_b.img` sha
  `e82c8591…`.

### 2026-12-09 (GPU clock: mfgpll + OPP 900 MHz lewat `mali_mhz`; dibangun, belum dijalankan)

- **Akar ~8 fps**: GPU tetap di `clk26m` (26 MHz) sejak bring-up. Di log gl7:
  `mali: GPU busy ... fragment 10 jobs 220 ms (22051 us each)` — satu job 22 ms. Config rosemary
  sendiri menyediakan OPP sampai **900 MHz** (`mtk_gpufreq_core.h`: `SEG_GPU_DVFS_FREQ0=900000`,
  `VOLT0=87500` = 875 mV; `VOLTn = 87500 − n·625`, 900→320 MHz; VSRAM0 975 mV).
- **Implementasi** di `mtk/mt6785/drivers/gpu/hakios.mtk6785_mali.c`:
  - Boot-arg **`mali_mhz=<N>`** (0 = tetap 26 MHz, default aman). Driver **membaca** VGPU dari
    MT6359 `BUCK_VGPU11_DBG0` (0x15a6; `400000 + vsel·6250` µV; read-only, rail tidak diubah),
    memilih OPP tertinggi dengan volt ≤ VGPU, lalu menaikkan clock.
  - MFGPLL di `apmixed@1000c000` (`mtk6785.dts`): CON0 0x250 (PLL_EN bit0), CON1 0x254
    (SDM_PCW_CHG bit31, POSDIV 26:24, SDM_PCW 21:0), PWR_CON0 0x25C (PWR_ON bit0, ISO bit1).
    `dds = ((f/100·2^posdiv)<<14)/26+5)/10`, posdiv /4 (≥375 MHz) atau /8; urutan vendor:
    `mfg_sel`→mainpll_d5 (3), tulis CON1, power PLL, `mfg_sel`→mfgpll (1) — dari
    `mtk_gpufreq_core.c __mt_gpufreq_clock_switch` dan `clk-pll.c mtk_pll_prepare`.
- **Build**: `tools/make-kernel.sh -j4` → `hakios-kernel` 14.836.848 B (17:48), string
  `mali: mfgpll %u MHz` ada; objek `CC hakios.mtk6785_mali.o`. Exit 2 hanyalah check_all_exports.
- **Image uji siap**: `/tmp/opencode/xnu-clock420-boot_b.img` sha `384fa0cf…` (37.736.448 B),
  boot args `… mali=1 mali_mhz=420 gl=1 glenv=HAKIOS_EGL_IMAGE=1`, `loader_return_after=60`,
  watcher 90 dtk, display default (fullscreen 1125×2436, tanpa fb_filter/fbfit/fb_flip).
  VGPU dibaca **dua kali** dan dibandingkan dengan ELR0 (target), diambil vsel terendah; kalau mux
  tidak menerima mfgpll, driver kembali ke crystal (26 MHz) dan mencatatnya.
- **Commit `bd3fad5`** (driver, +202/−6).
- **Tiga image uji siap** (payload `build-payload.bin` 24.884.608 B; semua `loader_return_after=60`,
  watcher 90 dtk, display default fullscreen):
  1. `xnu-clock420-boot_b.img` sha `384fa0cf…` — zero-copy + `mali_mhz=420` (uji pertama).
  2. `xnu-clock420-copy-boot_b.img` sha `7ddd64b0…` — copy path (tanpa `glenv`) + 420 (kalau zero-copy freeze).
  3. `xnu-clock900-zc-boot_b.img` sha `1d7ba93b…` — zero-copy + `mali_mhz=900` (driver memilih OPP
     sesuai VGPU; kalau VGPU 875 mV → 900 MHz, kalau 800 mV → 850 MHz, dst).
  Fallback paling aman tetap image gl5 `a28a1ef9…` (copy path, 26 MHz).
- **BELUM dijalankan di HP** (HP dicabut pengguna). Rencana uji: flash `boot_b` via `dd`, set slot b,
  boot; cek log `mali: mfgpll …`, `MiniIOMobileFramebuffer: … frames in … (X a second)`, `hakios-gl:
  frame`. Kalau 420 stabil → uji 900. Kalau zero-copy freeze → copy420 untuk memisahkan zero-copy vs
  clock. Kalau mux/PLL gagal, log akan menyebutnya dan GPU tetap di 26 MHz.

### 2026-12-09 (zero-copy HIJAU: IOSurface dibaca GPU langsung, frame 2,6–7,2 ms)

- **Akar crash gl6 ditemukan dari log**: `pan_kmod_bo_import()` memanggil `lseek(fd, 0, SEEK_END)`
  pada **ID IOSurface** (bukan dmabuf) → `invalid dmabuf size` 4× → jalur error `err_close_handle`
  (GEM_CLOSE `0x9`) → NULL → `panfrost_bo_import` deref NULL → SIGSEGV 0x8. Simbolisasi:
  `0x7d12a0 _pan_kmod_bo_import`, `0x6ae88c _panfrost_bo_import+0x8c`; disasm `bl 0x7d12a0` lalu
  `ldr x9,[x0,#8]` dengan x0=0. Bukti log: `logs/xnu-2026-12-09-zero-copy-dmabuf-size.log`.
- **Fix**: `hakios_drm_surface_size()` di shim (`tools/mesa/hakios-drm/hakios.drm.c` + `xf86drm.h`)
  memakai `kHakiosSurface` describe (`handle=0xffffffff`) untuk ukuran buffer; `pan_kmod.c` memakainya
  di `#ifdef __APPLE__` menggantikan `lseek`. Patch `tools/mesa/panfrost-darwin.patch` sekarang 7 file
  (163 baris). Tidak ada perubahan kernel: `kPanfrostGetBOOffset` sudah memberi GPU VA
  `b->address`, dan `panfrost_kmod_vm_bind` (legacy) memakai offset itu sebagai `va.start`.
- **Bukti di HP** (image `4ff28d45…`, boot args `… mali=1 gl=1 glenv=HAKIOS_EGL_IMAGE=1`,
  `loader_return_after=0`): `invalid dmabuf size` **0**, `SIGSEGV` **0**,
  `hakios-gl: frame 1: … 0 pictures copied out, 1 drawn in place; 60609 us`,
  frame 2 `7198 us`, frame 3 `2621 us`, frame 4 `20477 us`; sebelumnya (copy) 66–130 ms/frame.
  `mali: GPU busy 0% of 46 s: vertex and tiler 11 jobs 10 ms, fragment 10 jobs 220 ms`.
  SpringBoard 142 baris, `MiniIOMobileFramebuffer: swap 1…`, 0 error.
  Log: `logs/xnu-2026-12-09-zero-copy-works.log` (sha `07f53e02…`).
- **Commit `0bbb8e8`** (shim + patch). Default tetap copy (`HAKIOS_EGL_IMAGE` tidak diset);
  boot-arg `glenv=HAKIOS_EGL_IMAGE=1` mengaktifkan zero-copy.
- **Catatan siklus uji**: `XNU_RETURN_AFTER=0` membuat watcher `psci_system_reset()` → LK mencoba
  slot b lagi → total 6–8 menit. Mulai berikutnya pakai `loader_return_after=60`
  (`-DXNU_RETURN_AFTER='"60"'`, watcher 120 dtk sebagai jaring aman): XNU menyerahkan log sendiri,
  `xnu_returned()` menyimpan ke ramoops lalu **`chain_android()` langsung** — tanpa reset/retry LK,
  ~2 menit per siklus, log tetap tersimpan.

### 2026-12-09 (zero-copy: wrapper diekspor, jalur import panfrost belum siap)

- `glEGLImageTargetTexture2DOES` tidak di-generate mapi (`glapi_mapi_tmp.h` = 0 kemunculan);
  wrapper diekspor dari OSMesa (`_glEGLImageTargetTexture2DOES`, 1297 gl*), dipanggil via `dlsym`.
- Namun `_mesa_EGLImageTargetTexture2DOES` → import IOSurface panfrost crash: `ldr x9,[x0,#8]`
  dengan x0 NULL di libOSMesa+0x6ae88c; backboardd SIGSEGV 4×. Jalur `resource_from_handle`
  panfrost untuk IOSurface belum selesai (dispatch/frontend hook).
- Zero-copy dijadikan **opt-in**: `glenv=HAKIOS_EGL_IMAGE=1`; default kembali ke copy path yang
  terbukti (image kerja `a28a1ef9…`, sudah ditulis ulang ke boot_b). Commit `d8a2006`.
- Berikutnya: perbaiki import IOSurface panfrost, lalu ukur fps (baseline copy ~10 fps/10 MB per
  frame).

### 2026-12-09 (M2: CoreAnimation di Mali lewat panfrost — Apple logo & SpringBoard dari GPU)

- `gl=1` memuat `libhakios.gl` di backboardd; CoreAnimation membuat konteks **OpenGL ES 3 Mesa
  panfrost** di Mali-G76, mengompilasi shader, dan menampilkan frame. Bukti:
  `hakios-gl: an OpenGL ES 3 context ... Mali-G76 (Panfrost)`, `mali: GPU busy ... vertex and tiler
  11 jobs, fragment 10 jobs 218 ms`, `SpringBoard` 38 baris, `MiniIOMobileFramebuffer: swap 5` —
  user melihat **logo Apple**.
- Jebakan: `glEGLImageTargetTexture2DOES` **tidak diekspor** libOSMesa, tetapi
  `OSMesaGetProcAddress` tetap memberi dispatch stub → SIGSEGV 0x8 di backboardd (5× restart).
  Fix: guard `dlsym` di `gl_osmesa.c` → fallback **copy** IOSurface; 0 SIGSEGV setelahnya.
- Bottleneck: copy IOSurface ~10 MB/frame, 66–100 ms/frame (~10 fps). Zero-copy menunggu entry
  GL_OES_EGL_image benar-benar ada di OSMesa (perlu patch mapi/def), atau optimasi copy.
- Loop boot diperbaiki: `xnu_returned` sekarang `chain_android()` (bukan reset ke image yang sama).
- Commit `7200c30`; log `logs/xnu-2026-12-09-mali-ca-gpu-ui.log` (sha `c062819d…`).
- Handler sinyal sekarang menyebut modul+fungsi tiap frame (`dladdr`).

### 2026-12-09 (M1 hijau: Mesa Panfrost di Mali-G76 menggambar + readback)

- Shim `tools/mesa/hakios-drm` sekarang mendukung **panfrost**: `drmOpenWithType("panfrost")` membuka
  service **HakiosMali**, `drmGetVersion` melaporkan **DRM 1.1** (versi yang hanya meminta param yang
  kernel jawab; 1.3+ akan meminta `SYSTEM_TIMESTAMP` yang tidak ada), dan syncobj dibuat palsu
  (fence selalu signalled karena submit kernel blocking).
- Patch baru `tools/mesa/panfrost-darwin.patch`: build panfrost kmod dengan shim, mmap BO lewat
  `IOConnectMapMemory64`, `osmesa_create_gpu_screen()` memakai `panfrost_drm_screen_create`.
  `DRIVERS=softpipe,panfrost tools/mk-mesa.sh` **berhasil bersih dari patch** (rc=0, libOSMesa
  14.866.176 B, 1296 fungsi gl).
- **gl_test di HP:** `Mesa; Mali-G76 (Panfrost); OpenGL ES 3.1 Mesa 25.0.7`;
  1080x2400 digambar **69 ms**, readback 93 ms, error 0, triangle 26% (sesuai geometri), sudut
  merah/hijau/biru benar. Log `logs/xnu-2026-12-09-mali-panfrost-gl1.log` (sha `7bf5caf4…`).
- Commit `09f21e0`. Berikutnya M2: EAGL + IOSurface + CoreAnimation lewat GLES/panfrost
  (`gl=1`), termasuk `osmesa_surface_resource` untuk panfrost.

### 2026-12-09 (Mali dari user space: M0a+M0b hijau — param, BO, submit write-value)

- Program `userland/src/mali_test.c` (dibangun `userland/build.sh`, `RC=rc.mali`) membuka service
  IOKit **HakiosMali** dari userland XNU dan memanggil interface DRM panfrost.
- **M0a:** semua param 0..40 dijawab (param 0 `GPU_PROD_ID=0x7211`, param 2 `0xf`); 41..47 ditolak
  rapi `0xe00002c2`; `CreateBO` 16 KB handle 1 GPU VA `0x1000000`; `MmapBO` +
  `IOConnectMapMemory64` 16384 B; pola tulis/baca **identik**; `GetBOOffset` = VA yang sama;
  `GEM_CLOSE` OK, close kedua ditolak; 1000 buffer dibuat+dikembalikan tanpa bocor.
- **M0b:** job `WRITE_VALUE` dikirim lewat `kPanfrostSubmit` (jc = VA BO, chain di BO) →
  `kPanfrostWaitBO` selesai → nilai `0xc0ffee01` muncul di BO. **0 failures.**
- Log: `logs/xnu-2026-12-09-mali-userland-m0b.log` (41.220 B, sha `b644ca7e…`).
- Catatan: tes dijalankan dari `etc/rc` (init) sebelum launchd; program `sleep(90)` di akhir supaya
  watcher (60 s) sempat menyimpan log dan kembali ke Android. Job launchd `com.hakios.demo` di
  setup ini berhenti di "pending spawn, on-demand-only" (belum dipakai).
- Image uji: `xnu-malitest4-boot_b.img` (`24f8bd39…`), boot-args `… touchscreen=2 mali=1`.
- Berikutnya: M1 — Mesa panfrost untuk Darwin + `gl_test` triangle lewat HakiosMali; shim
  `tools/mesa/hakios-drm` masih msm/freedreno-only (belum mendukung panfrost/HakiosMali).

### 2026-12-08 (Mali-G76: bring-up dari kernel berhasil, step 6/6, job identity + page table)

- Driver kernel `mtk/mt6785/drivers/gpu/hakios.mtk6785_mali.c` dijalankan di HP dengan boot-arg
  `mali=1` (kernel `ac9dcd49`, config `CONFIG_HAKIOS_MTK6785_MALI=y`, commit `1211612`).
- Image uji: `xnu-gputest-boot_b.img` (`fbe8de68…`), loader normal + watcher 60 s `LOG_SAVE=10`,
  boot-args `cpus=4 epoch=… root_apfs=ufs0 touchscreen=2 mali=1`; slot b diaktifkan lewat
  `bootctl set-active-boot-slot 1` (bukan dd misc).
- Log `logs/xnu-2026-12-08-mali-step6.log` (261.242 B, sha `91518b31…`) memuat:
  `mali: GPU_ID 0x72110000 (Mali-G76 r0p0), shader cores 0xf, tiler 0x1, L2 0x1: all powered`,
  job WRITE_VALUE identity `0xc0ffee01` sukses, job yang sama lewat page table GPU sukses,
  `mali: came up to step 6 of 6`; IOKit `HakiosMali` start.
- Setelah watcher, loader kembali ke Android; `boot_b` masih image GPU, `misc` slot a.
- Catatan: `mali=1` hanya memicu bring-up; UI tidak menjadi cepat karena SpringBoard dirender CPU
  (tidak ada Metal driver untuk Mali). Jalur akselerasi userland berikutnya: IOKit `HakiosMali`
  (panfrost DRM) + Mesa/panfrost, belum dibangun.
- Probe loader `-DGPU_PROBE=1` tidak dipakai lagi: dua percobaan berakhir "instant fastboot" dan
  log probe tidak sampai pstore; control image (loader normal) lewat slot b yang sama berhasil.

### 2026-12-08 (touch FT5452: DMA hidup -- polaritas gate INFRA terbalik + report 0x00/63)

- **Akar masalah AP-DMA:** gate `INFRA*_CG` di MTK itu **set = clock mati, clear = clock nyala**
  (`clk-gate.c`: `mtk_clk_gate_ops_setclr.enable = mtk_cg_clr_bit`, `is_enabled = bit_is_cleared`,
  jadi STA bit 0 = on). Driver menulis `INFRA1_CG_SET` (0x88) bit 18 → AP_DMA justru **dimatikan**;
  `INFRA1_STA` terbaca `0x40000` dan semua tulis register DMA diabaikan (`DMA_EN` 0, `CON` tetap
  0x8). Fix: tulis bit ke **CLR** (`INFRA0 0x84`, `INFRA1 0x8c`, `INFRA2 0xa8`). LK sudah
  meninggalkan gate ON (`STA 0` di ketiga bank), jadi CLR tidak mengubah apa pun — yang penting
  jangan pernah menulis SET.
- Register I2C controller = **16-bit** (`i2c-mtk.c` `writew/readw`); blok AP-DMA = 32-bit.
  Ditambah `TRANSFER_LEN`: baca murni memakai `rlen`, WrRd memakai `wlen` + AUX `rlen`.
- **Report FTS** (dari vendor `FT3518/focaltech_core.c`): `buf[0]=0x00`, `fts_read` 2 msg →
  `mt_i2c_should_combine()` menjadikannya **WrRd 1 + 63 byte lewat DMA**. `pnt_buf_size =
  10*6+3 = 63`. `FTS_TOUCH_POINT_NUM=2`, `FTS_TOUCH_X_H_POS=3` relatif ke data (tanpa echo
  register), jadi base di buffer kita (buffer[0] = reg) = **4**, bukan 3.
- **Bukti di HP:** `clock gates before/after: infra0 0, infra1 0, infra2 0`;
  `dma setup: ctl 0x3e en 0x3 con 0x8 int 0 txlen 0 rxlen 0x3f`; **nol `timed out`** dalam
  60 detik watcher (sebelumnya ~100 per run). `ctl 0x3e` tetap tanpa bit 8/9 — IP ini memang
  tidak memakainya; DMA tetap jalan lewat `DMA_EN`.
- Artefak: kernel `4ae5aebc…`, image produksi `26d6510a…` (boot_b), watcher `c7163069…`.
- **Terverifikasi user 2026-12-08: sentuhan di UI iOS BEKERJA** dengan image produksi
  `26d6510a…`. UI terasa sangat lag karena Mali-G76 masih dimatikan (semua rendering di CPU) —
  itu target berikutnya, bukan bug touch. `digitizerEnabled: NO` dari backboardd ternyata tidak
  menghalangi event.
- Setelah uji, HP dikembalikan ke slot A (Android 13, `sys.boot_completed=1`) lewat
  `fastboot set_active a` + `fastboot reboot`; `boot_b` tetap berisi image produksi touch.
  Rencana berikutnya: driver Mali-G76 (tahap terpisah, §7.7), lalu performa UI.

### 2026-12-07 (touch FT5452: driver aktif, baca report lewat AP-DMA timeout)

- Driver MT6785 terdaftar sebagai **`hakios_tcm_init()`** dan hanya lanjut dengan boot-arg
  **`touchscreen=2`**. Boot-args sebelumnya tidak memuatnya, jadi driver diam tanpa pesan.
- Dengan `touchscreen=2`: log kernel (watcher, 261 KB) memuat
  `mtk6785touch: the FT5452 is up; its line is asserted, looked at every 8000 us`
  → power/reset/chip-ID lewat FIFO **berhasil**; `/dev/hakios-touch` ada; backboardd/SpringBoard
  membuat touch stream.
- Namun baca report 62 byte lewat **AP-DMA I2C0** selalu `i2c 0x38 timed out: status 0`
  (101× dalam satu run). Percobaan pertama (perintah lewat FIFO + `DMA_CON=1` RX, hanya RX
  address/len) **belum berhasil**.
- Berikutnya: bandingkan urutan register DMA dengan vendor `i2c-mtk.c` (clock/handshake
  `DMA_EN`/`DMA_INT_FLAG`/`MCU_INTR`), atau pakai FIFO dengan refill; cek juga init FTS yang
  dilakukan Android (firmware `focaltech_ts_fw_samsung.bin` gagal `-2` di Android, tetapi driver
  tetap probe dan touch bekerja).
- Artefak: kernel `9f93e98c…` (touch fix), image watcher `916645dc…` (log 261 KB).

### 2026-12-07 (TEROBOSAN DISPLAY: fb LK = 0x7bd20000; SpringBoard tampil di layar)

- **Framebuffer LK yang benar `0x7bd20000`**, bukan `0x7e605000`. Sumber: DT `chosen/atag,videolfb`
  (u32 pertama) dan dmesg Android `disp_hal_allocate_framebuffer: pa_start=0x7bd20000,
  pa_end=0x7dffffff`. Properti DTBO `atag,videolfb-fb_base_l = 0x7e605000` adalah nilai stale dan
  **bukan** yang dipindai panel.
- Bukti: paint penuh di `0x7bd20000` → layar **hijau penuh**; paint di `0x7e605000` → logo LK
  tidak berubah.
- Perbaikan: `devices/rosemary/loader.h` `BOARD_LK_FB_BASE = 0x7bd20000`; `display_find()`
  menerima alamat OVL di DRAM `[0x40000000, 0x80000000)` (bukan window `0x7e605000`).
- Uji UI (display aktif, `return_after=60`, `LOG_SAVE=0`, `root_apfs=ufs0`): **SpringBoard tampil
  di layar** — ikon Photos/App Store/Settings, log `MiniIOMobileFramebuffer: map … 1125x2436`,
  lalu loader hold `the log is in ramoops; reset to fastboot and boot slot a`.
- Catatan: teks kuning (log kernel/loader) masih terlihat di area latar UI yang transparan;
  `xnu_returned` pada run ini **gagal** menulis log ke zona (pstore tetap tag paint) — watcher
  adalah kanal log yang terbukti (log 13e 261 KB kemungkinan dari snapshot watcher).

### 2026-12-07 (display path loader terbukti jalan; layar tetap logo LK)

- Build display aktif (`SKIP_DISPLAY=0`, `TRACE_TAGS=1`, `TRACE_STOP=1`, `BISECT_AT=4`,
  `XNU_LOG_SAVE_SECONDS=0`): **P1, P2, P3 muncul** → `display_find()`/`fbcon_init()` **tidak
  hang**; jalur display loader sehat sampai sebelum jump.
- `display_find()` juga dimasuki (tag `D0 display_find entered`, BISECT_AT=11).
- Meski begitu, **layar tetap logo Redmi**: menulis ke `0x7e605000`/alpha-off tidak mengubah
  gambar yang dipindai panel. Data OVL0 (`SRC_CON`, L0/L1 CON/ADDR/PITCH) belum terbaca karena
  boot OVL_DUMP kena gejala "langsung fastboot" (lihat di bawah).
- Gejala berulang: setelah `adb reboot` dengan `misc-b` (slot `_b`), kadang LK **langsung
  fastboot** (±30 dtk) dan image b tidak dijalankan; kadang berjalan normal. Ini yang membuat
  beberapa uji (fb-test, fbdriver, OVL_DUMP) tidak menghasilkan log. Belum dipisahkan:
  BCB/retry slot vs perilaku LK.
- Status akhir sesi: Android slot `a` sehat; `boot_b` = OVL_DUMP (`95197af3…`).

### 2026-12-07 (debug tag loader: watcher `XNU_LOG_SAVE_SECONDS=10` mengosongkan zona)

- Gejala: banyak image loader (D, D2, Build A/C) **tidak** meninggalkan tag di pstore, padahal
  early-halt/WDT membuktikan LK mengeksekusi `_start`; build yang park tepat setelah P0 selalu
  menulis tag.
- Bisect tag+park: P0 (masuk main), PW (setelah `wdt_disable`), PR (sebelum `plog_reset`),
  P1 (setelah `plog_reset`), P2 (setelah `boot_choice`), R0–R4 (di `run_xnu`) **semua muncul**.
  Hanya build yang sampai P3 (`TRACE_STOP`) yang zonanya kosong.
- Penyebab: `run_xnu` memanggil `watcher_start()`, dan syarat di `watcher_start()` adalah
  `if (!XNU_WATCH_SECONDS && !XNU_LOG_SAVE_SECONDS) return;`. `XNU_LOG_SAVE_SECONDS`
  **default 10**, jadi watcher tetap start meski `XNU_WATCH_SECONDS=0`; snapshot pertamanya
  memanggil `plog_reset()` + `save_log()` (log kosong saat loader park) → **zona pstore
  dikosongkan**. Inilah yang selama ini menghapus tag P1–P3 dan membuat build normal tampak
  "tidak jalan".
- Konfirmasi: `BISECT_AT=4` (park di P3) + `-DXNU_LOG_SAVE_SECONDS=0` menampilkan
  `P1 after plog_reset`, `P2 after boot_choice`, `P3 before jump` (tick unik tiap boot).
- Konsekuensi: untuk uji yang butuh tag loader bertahan, build dengan
  `-DXNU_LOG_SAVE_SECONDS=0` (mis. saat `XNU_WATCH_SECONDS=0`). Watcher tetap berguna untuk
  hang XNU, tetapi snapshot-nya memang mengganti isi zona (desain).
- Image konfirmasi: `/tmp/opencode/xnu-bisect4nw-boot_b.img`, sha `49867b44…`.

### 2026-12-07 (flashboot + cryptex di UFS BERHASIL: Darwin sampai SpringBoard, headless)

- **Image 13e** (`/tmp/opencode/xnu-13e-boot_b.img`, sha `baf150e2…`): `root_apfs=ufs0`,
  display dilewati (`-DSKIP_DISPLAY=1`), watchdog 90 s, `loader_return_after=60`,
  `XNU_RETURN_HOLD=1`.
- **pstore `console-ramoops` 261.164 B, sha `9cac168f…`**, disimpan sebagai
  `logs/xnu-2026-12-07-13e-flashboot-springboard.log`. Isinya:
  `the Darwin root volume on /dev/ufs0 as the root` [ok],
  `the Darwin volume is the root, the RAM part of the boot on /private/preboot` [ok],
  `the OS cryptex (/dev/ufs0,c=1) on /private/preboot/Cryptexes/OS`,
  `the App cryptex (/dev/ufs0,c=2) on /private/preboot/Cryptexes/App`,
  `checks, 0 failed`, `launchd.darwin`, **SpringBoard** (170 baris), tanpa panic.
- Artinya: root pindah ke volume Darwin di `xnusys` (UFS), **kedua cryptex termount dari
  container 1/2 di flash**, init lulus 0 gagal, userland Darwin + SpringBoard berjalan.
- **Layar tetap logo LK** karena XNU tidak diberi framebuffer. Begitu framebuffer diberikan
  (13f/13g, `fb_base=0x7e605000`), boot mati sebelum sempat mengembalikan log
  (`MiniIOMobileFramebuffer: no usable boot framebuffer (1080x2400, depth 0)` ada di log 13e).
  Blocker sekarang **driver `MiniIOMobileFramebuffer`/OVL0-DSI MT6785**, bukan jalur boot.
- **Jebakan BCB terkonfirmasi:** `adb reboot bootloader` menulis `bootonce-bootloader` ke
  `misc` offset 0; LK lalu masuk fastboot (layarnya tampak seperti logo Redmi) dan image
  tidak pernah dijalankan. Selalu masuk fastboot lewat **Power + Volume Down**; BCB command
  harus nol (32 byte pertama `misc`).
- **Marker:** `marker_set()` hanya `wr32`; tulisan loader dengan cache ON hilang saat reset.
  flushtag (`-DLOADER_FLUSHTAG=1`) membuktikan loader jalan dan membaca marker
  `4e44584e` (`MARK_DONE`). Setiap clear marker harus diikuti `plog_flush()`.

### 2026-12-06/07 (run 7: root dari `xnusys` di UFS — volume "System" terbaca dari flash, launchd.darwin mulai)

**Tujuan:** membuktikan boot dengan root di flash (bukan RAM), memakai `xnusys` yang baru dibuat (§7.9.4).

**Perubahan kode (2 baris + 1 header):**
- `devices/rosemary/loader.h`: `XNU_ROOT_UFS 1` (dan `XNU_ROOT_EMMC` tetap 0) → boot-args
  `rd=md0 ufs_root=1`; komentar diperbarui dengan angka `xnusys` yang terukur.
- `mtk/loader/mtkloader.c` (bagian `memory-map`): payload `ramdisk` dipublikasikan sebagai
  **`RAMDisk1` (md1)** tidak hanya untuk `XNU_ROOT_EMMC` tapi juga `XNU_ROOT_UFS` — sebab
  `stage0` selalu me-mount `/dev/md1` ke `/redwood` (`userland/src/stage0.c:27`). Tanpa ini
  payload akan jatuh ke `md0` dan stage0 tidak menemukan apa pun.
- Tidak ada perubahan driver kernel dan tidak ada rebuild kernel: `hakios-kernel` (14.808.280 B)
  sudah berisi `mtk6785_keys` + `mtk6785_ufs` (dicek dengan `strings hakios-kernel`: `mtk6785ufs: …`,
  `no xnusys partition or the host refused the takeover`).

**Image uji:** `backup/2026-12-06-current/xnu-test7-ufsroot-boot_b.img` — 33.882.112 B, loader
40.056 B (`-DMENU_DEFAULT_XNU=1 -DXNU_WDT_SECONDS=0 -DXNU_CORES=4 -DXNU_WATCH_SECONDS=600
-DXNU_RETURN_AFTER="180" -DXNU_EXTRA_ARGS="cpus=4 epoch=…"`); payload 19.002.744 B = kernel +
`userland/root.apfs` (4 MiB), **tanpa** komponen `system` (jadi tidak ada `RAMDisk`/`md0`).
Di-flash ke `boot_b`, `set_active b`, reboot; Android slot `a` tidak disentuh.

**Log:** `logs/xnu-2026-12-06-boot_b-run7-ufsroot.log` (120.610 B, `console-ramoops`).
Baris kunci:
- `mtk6785ufs: LUN 0: no GPT header at block 1 (4096-byte blocks)` (LUN 0/1 memang bukan
  pemegang GPT pada unit ini), lalu
  `mtk6785ufs: LUN 2, 4096-byte blocks: "xnusys" at block 12731904, 11265 MB, read only`.
- `BSD root: ufs0, major 2, minor 0` — **root bukan RAM disk lagi**.
- `apfs: volume 0 "System" of container 0 (at 0 MB): 45044 files, 16547 directories, 601946
  blocks of 4096 used` — seluruh userland Darwin dibaca **dari flash** lewat driver UFS
  read-only (2,3 GiB), bukan disalin ke DRAM.
- `load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development` →
  `/sbin/launchd` = `stage0` (dari volume flash, sesuai `userland/build.sh:58`).
- `apfs: volume 0 "redwood" of container 0 (at 0 MB): 459 files, 18 directories, 169 blocks` —
  stage0 me-mount `md1` (payload `root.apfs`) → jadi perbaikan `RAMDisk1` benar.
- `=== 36 checks, 1 failed ===` — 36 cek (bukan 22 lagi, karena volume System ada): semuanya
  `ok` kecuali satu, `[FAIL] run a program through dyld and the shared cache`.
- `/redwood/etc/rc` → `exec /sbin/launchd.darwin` — **launchd asli Darwin (dari flash) berjalan**,
  `libignition` mencatat `launchd.darwin` + `hello from launchd.darwin.1`, lalu
  `panic: initproc failed to start … Library not loaded: /usr/lib/libSystem.B.dylib`.

**Kenapa panic:** `libSystem.B.dylib` dan seluruh isi `/usr/lib` datang dari **dyld shared cache**
di OS cryptex (`Cryptexes/OS`), bukan dari volume System. Kernel hanya mengambil cache itu dari
`Cryptexes/OS` (`bsd/vm/vm_unix.c`, lihat komentar `userland/build.sh` bagian `flashboot.apfs`),
dan pada image ini belum ada cryptex sama sekali — karena itu `shared_region: …
vm_shared_region_start_address() failed` dan cek dyld gagal. Ini tepat langkah `FLASHBOOT=1`
berikutnya: boot volume `flashboot.apfs` (stage0 + `/flash`), boot-arg `root_apfs=DEV`,
`init` (`flash_root`) memindahkan root ke volume Darwin dan mencangkokkan cryptex OS/App; untuk
HP, cryptex harus dibaca dari flash (`CRYPTEXES=flash`, ditulis di belakang volume Darwin) sebab
`flashboot.apfs` dengan cryptex ~1 GB tidak muat di boot image 64 MB dan window XNU ~1021 MiB.

**State:** `boot_b` = image uji 7; Android slot `a` normal (`sys.boot_completed=1`), fallback
otomatis ±252 s seperti run sebelumnya. Tidak ada partisi lain yang ditulis. Semua perubahan
belum di-commit; `backup/`, `logs/`, `userland/*.apfs` tetap untracked.

### 2026-12-06 (RAM boot dua RAM disk: system image mini + root.apfs; init 22 cek lolos)

**Temuan penting: `root.apfs` bukan root filesystem.** `root.apfs` adalah volume kecil (4 MiB) yang
di-mount stage0 ke `/redwood`; root sebenarnya adalah **system image** yang `/sbin/launchd`-nya =
`stage0` (`userland/src/stage0.c`). Buktinya dari uji sebelumnya: kernel me-mount volume "redwood"
lalu panic `exec of /sbin/launchd failed, errno 2`. Rencana "tes root.apfs sebagai root" karena itu
diganti: system image mini yang berisi stage0 + root.apfs sebagai `md1`.

**IPSW dan image userland.** `sysimage/unpack.sh` selesai (`sysimage/rootfs` 2,9 G, dyld shared
cache 2,6 G, cryptex 26 M, App cryptex 11 M). `REST=1 userland/build.sh` menghasilkan
`userland/root.apfs` 4 MiB (459 file) dan `userland/system.apfs` **2.476.732.416 B** (604.671 blok
4096; NXSB valid). `xnuloader/identity.h` sekarang identitas asli dari DeviceTree IPSW
(iPhone10,3 / D22AP); decoder LZFSE belum ada di mesin, jadi `lzfse` dibangun dari
github.com/lzfse/lzfse ke `xnu-deps/host/bin/lzfse` (Makefile upstream tidak punya target `lzfse`,
jadi `mkidentity.sh` gagal di jalur otomatisnya).

**Perubahan loader.** `mtkloader.c` menerima entry payload baru `system` (image sistem di
`SYSTEM_PA` `0xc8000000`, di dalam window XNU 1 GB) dan memakai jalur `RAMDisk`=system /
`RAMDisk1`=payload ramdisk yang sudah ada untuk boot flash. `userland/mini-system.sh` membuat
`userland/system-mini.apfs` 4 MiB: `/sbin/launchd` = `obj/stage0` plus direktori
`/dev /private/var /tmp /redwood`. Loader normal 39.552 B; loader tes 39.848 B.

**Uji 4** (`xnu-test4-minisys-boot_b.img` sha `df84fbaf…`; log
`logs/xnu-2026-12-06-boot_b-run3-minisys.log`, 117.995 B). `boot_b` di-flash, `set_active b`,
reboot; fallback ke slot a setelah 256 dtk. Log:
- loader: `system image from the payload: 4096 KB at 0xc8000000`,
  `md0 0xc8000000 (the system image), md1 0xc41bc000`.
- kernel: `apfs: volume 0 "system" … 1 files, 6 directories` sebagai root, `bsd_init: done`.
- stage0 me-mount `md1`: `apfs: volume 0 "redwood" … 459 files, 18 directories`, lalu
  `=== init: process 1, started as /redwood/sbin/init ===`.
- **`=== 22 checks, 0 failed ===`**: sysctl kernel, ramfs di `/private/var`, 111 direktori data
  volume, walk APFS, `/dev/zero`, `/dev/null`, `/dev/random`, tidur 200 ms vs jam dinding 203 ms,
  devfs ter-mount, `/redwood/lib/libhakios*.dylib` terdaftar untuk injeksi.
- `/redwood/etc/rc` = `exec /sbin/launchd.darwin` → `/sbin/launchd.darwin: No such file or
  directory` (mini image tidak membawa userland Darwin), lalu `=== init: done ===`, `RB_HALT`,
  unmount `/private/var`, `/redwood`, `/`; timer loader mengembalikan ke LK → fallback slot a.

**Arti.** Seluruh jalur boot terbukti di HP **tanpa menulis partisi apa pun selain `boot_b`**:
LK → mtkloader → XNU → APFS (dua volume) → stage0 → init → 22 cek → etc/rc. Blocker berikutnya
bukan kode boot lagi, melainkan ukuran: `system.apfs` 2,48 GB tidak muat di window RAM 1 GB, jadi
Darwin penuh harus dibaca dari flash (partisi `xnusys`, §7.9), yang butuh izin pengguna karena
menyusutkan `userdata` Android.

**Belum.** `xnusys` belum dibuat; Darwin userland (launchd, dyld cache, SpringBoard) belum jalan;
touch/GPU belum dijalankan. `boot_b` sekarang berisi image uji 4; OrangeFox dapat dikembalikan dari
`backup/2026-12-06-current/boot_b.img`. Semua perubahan kode belum di-commit.

### 2026-12-06 (XNU boot pertama di rosemary: root md0, userland pid 1, GPT UFS terbaca)

**Uji 1 (`emmc_root=1`, `xnu-test-boot_b.img` sha `e06826de…`; log
`logs/xnu-2026-12-06-boot_b-run1.log`).** mtkloader jalan di HP: DT diparse, XNU di `0xc3004000`
entry `0xc34194a8`, `framebuffer 0x7e605000 pitch 4352`, `OVL0 L0_CON`, `CNTFRQ 13000000`,
watcher cpu7. XNU 22.5.0 boot: GICv3 + PPI 27, pmap/VM, `initialize_screen b=7E605000 w=0x438
h=0x960 r=0x1100`, `MiniIOMobileFramebuffer: display 1125x2436 on a panel of 1080x2400 (4352
bytes per row)`. Panic: `IOFindBSDRoot: emmc_root=1, but the eMMC's xnusys partition could not
be read` — loader memakai default X6826B `XNU_ROOT_EMMC=1`, salah untuk board UFS ini. Setelah
loader kembali, Android slot b gagal dan LK fallback ke slot a setelah ±4 percobaan. Tidak ada
partisi yang ditulis selain `boot_b` (flash image tes).

**Perbaikan.** `mtkloader.c` menambah `XNU_ROOT_UFS` (`ufs_root=1`,
`hakios.mtk6785_ufs.c`) di samping `XNU_ROOT_EMMC`, dengan `#error` bila keduanya aktif;
`devices/rosemary/loader.h` memaku `XNU_ROOT_EMMC 0` dan `XNU_ROOT_UFS 0` (yang terakhir sampai
`xnusys` ada). Boot-args sekarang `rd=md0` saja. Loader normal 36.472 B; loader tes 36.768 B.

**Uji 2 (`rd=md0`, `xnu-test2-boot_b.img` sha `f12f3fc2…`; log
`logs/xnu-2026-12-06-boot_b-run2-md0.log`).** Isi `boot_b` diverifikasi dengan membaca partisi
balik (`head -c 33409024 | sha256` = sha image). Hasil:
- `BSD root: md0, major 1, minor 0`, `bsd_init`/`vfs_mountroot`/`mountroot_post_hook` selesai.
- Driver UFS pertama kali jalan: `mtk6785ufs: LUN 0/1: no GPT header at block 1 (4096-byte
  blocks)`, `LUN 2: GPT has no "xnusys" partition`; repetisi `command 0x00 failed: ocs 0x0 upiu
  0x21 response 0x1 status 0x2`; `no xnusys partition or the host refused the takeover`. GPT
  ada di LUN 2 dan memang belum punya `xnusys` (sesuai AGENTS §7.9), bukan kesalahan alamat.
- `load_init_program: attempting to load /sbin/launchd` lalu
  `Hello from user space on Darwin!`, `I am process 1, uid 0, console fd 0.`,
  `kernel.ver=2.1.13-hakios-darwin22.5-mt6785-gc24467f3-dirty` — **userland pertama di
  rosemary**.
- `pid 1 exited -- no exit reason available -- (signal 0, exit 0)` lalu
  `panic: initproc failed to start …`: wajar, `userland/hello` mencetak lalu keluar; ia bukan
  launchd sungguhan.
- Fallback ke slot a setelah ±75 detik; Android kembali normal.

**Koreksi terhadap pembacaan log yang beredar.** `md1` di uji 1 bukan pembacaan `root.packfs`
dari eMMC: saat `sys_size=0` dan `XNU_ROOT_EMMC=1`, loader mempublikasikan ramdisk payload
sebagai `RAMDisk1` (menjadi `md1`) supaya stage0 yang me-mount; saat `XNU_ROOT_EMMC=0` ia
menjadi `RAMDisk` (`md0`, root). `Added memory device md0/rmd0 … for 0x8000` adalah ramdisk
16.528 B (dibulatkan 32 KiB) yang didaftarkan kernel. `CONFIG_HAKIOS_MTK_EMMC` adalah driver
eMMC MT6768 dan tidak perlu diaktifkan di rosemary; MSDC0 `0x11230000` bukan jalur storage
board ini (UFS `0x11270000`).

**Belum.** `xnusys` belum ada (GPT LUN 2 sudah terbaca; membuat partisi = menulis GPT/userdata,
butuh izin pengguna), userland Darwin asli (`root.apfs`/`system.apfs`) belum ada, touch/GPU
belum dijalankan. `boot_b` sekarang berisi image tes2; OrangeFox dapat dikembalikan dari
`backup/2026-12-06-current/boot_b.img`.

### 2026-12-06 (backup + uji set_active + image tes XNU boot_b; audit touch)

**Backup dan slot (detail di §7.9.3).** HP tersambung lagi sebagai `D6K7PZ9HNNT8TCBU`; semua
pembacaan read-only, tidak ada partisi yang ditulis selain `misc` oleh `fastboot set_active`
(diuji dan dikembalikan). Yang diambil dan diverifikasi sha256 host==device:
`boot_a` (`1ea6…`, Evolution X), `boot_b` (`20ca…`, byte-identik dengan `recovery.img` OrangeFox),
`misc`, `dtbo_a/b`, `vbmeta_a/b`, `vbmeta_system_a/b`, `vbmeta_vendor_a/b`, `lk_a/b`,
`boot_para`, `para`; semuanya di `backup/2026-12-06-current/` + `MANIFEST.txt`.
Temuan: **OrangeFox ada di `boot_b`, bukan `boot_a`**; `boot_a` masih Evolution X. `fastboot
getvar all`: `current-slot a`, `slot-count 2`, retry a/b `1`, successful a/b `yes`, unbootable
a/b `no`, `unlocked yes`, `secure no`. `set_active b` + reboot benar-benar masuk `fox_rosemary`
slot `_b`; `set_active a` + reboot kembali ke Android `_a`. `misc.slot_suffix` di offset 2048
mengikuti (`_b`/`_a`). `getvar current-slot` bisa masih `a` tepat setelah `set_active b`; jangan
pakai itu sebagai satu-satunya bukti sebelum reboot.

**Image tes XNU untuk boot_b.** Dibangun dari `backup/2026-12-06-current/boot_a.img` (Evolution X)
dengan loader tes `MENU_DEFAULT_XNU=1`, `XNU_CORES=1`, `XNU_WDT_SECONDS=0`,
`XNU_WATCH_SECONDS=300`, `XNU_RETURN_AFTER="45"`, `XNU_VERBOSE=1`,
`XNU_EXTRA_ARGS="cpus=1 epoch=…"`; output `backup/2026-12-06-current/xnu-test-boot_b.img`
(33.409.024 B, sha256 `e06826de…`). Verifikasi: header v2/page 2048, kernel gz 17.803.598 B,
ramdisk 15.440.284 B, DTB 159.169 B, cmdline Evolution X; `res2` = 34.607.120 (Image),
`res3` = 34.869.264, dan payload di `res3` **byte-identik** dengan `build-payload.bin`
(14.824.968 B, kernel `hakios-kernel` 14.808.280 B sudah dicocokkan). Loader normal
(`mtkloader.bin` 33.608 B, sha `094d3f2f…`) dan `xnu-flashed-slot_a.img` (sha `4cdc3857…`)
dipulihkan seperti semula setelah build tes.

**Audit touch (source-level; belum dijalankan).** I2C0 400 kHz: `TIMING 0x0007`, `LTIMING
0x0008`, `HW_TIMEOUT 0x0484`, `CLOCK_DIV 0x0404`, `EXT_CONF 0x1801`, `DELAY_LEN 0x000a`
cocok dengan `i2c-mtk.c` (`clock-div 5`, parent `clk26m`). Pin 51/52 function 1 = SCL0/SDA0;
GPIO1 pull-up di iocfg_lt `PU 0x080` bit `3+pin`. MT6360 LDO2: VSEL `0x15`, ENABLE `0x11`
bit 6, 2.8 V `0x8a`, CRC8 — cocok dengan `mt6360_ldo_i2c.c`. DMA/INTR: `I2C_MCU_INTR_EN=1`,
`DMA_INT_FLAG=0`, `DMA_CON` TX/RX, `INTR_STAT` independen dari `INTR_MASK`; `dma_support=3`
(64-bit) sehingga tulis `TX/RX_MEM_ADDR2` benar. `I2C_INTR_ALL` sama dengan header vendor.
Tidak ada nilai yang perlu diubah; satu-satunya perbedaan yang disengaja adalah `INTR_MASK=0`
dan polling `INTR_STAT` (tanpa IRQ), supaya tidak ada interrupt storm.

**Evaluasi info AI Google (bukan instruksi).** Yang benar: XNU/mtkloader tidak menulis
`super`/system/vendor (driver UFS read-only, hanya mencari `xnusys`); boot_b bisa dipakai tes;
BROM/mtkclient jalur darurat; XNU tidak reboot sendiri ke Android. Yang perlu dikoreksi:
(a) `fastboot boot` belum terbukti ditolak LK — image kita sampai `OKAY` lalu `Booting FAILED`,
image stock malah macet saat transfer, jadi bisa USB/LK dan belum dipisah; (b) `system_b`/
`vendor_b` bukan block device terpisah, keduanya logical partition di dalam `super`; (c) retry
A/B di unit ini `1`, bukan 7, dan belum dibuktikan LK menghitung hang XNU sebagai gagal boot;
(d) tidak ada partisi recovery — `BOARD_USES_RECOVERY_AS_BOOT := true`, dan OrangeFox ada di
`boot_b`; (e) U-Boot/LK chainloader tidak perlu dan berisiko — mtkloader sudah chainload;
(f) panic string `rootvp not authenticated` tebakan, payload sekarang `userland/hello` (mockfs),
bukan Darwin; (g) XNU `-v` belum tentu bisa menggambar ke framebuffer, jadi jangan berharap
verbose log penuh; (h) touch itu I2C, bukan USB.

**Belum / berikutnya.** Tidak ada flash pada entri ini. Menunggu izin pengguna untuk
`fastboot flash boot_b backup/2026-12-06-current/xnu-test-boot_b.img` + `set_active b` + reboot.
Jalur pulang: hard reboot ke fastboot (Power+Vol Down) → `set_active a` → Android; kalau fastboot
tidak muncul, BROM/mtkclient. Untuk mengembalikan OrangeFox: `fastboot flash boot_b
backup/2026-12-06-current/boot_b.img` (atau `recovery.img` dari zip). Jangan menulis `boot_a`.

### 2026-12-06 (audit GPU vs DT/KT/panfrost + referensi Mali-G52: 4 bug diperbaiki, compile lolos)

**Sumber acuan:** `lineage-23.0` (kernel MT6785) dan `begonia_mali_probe.c` yang sudah diukur di MT6785.
Repo `Dracen-W/Mali-G52` (MT6768) dipakai hanya sebagai pembanding; **tidak ada register MT6768 yang
disalin** ke driver MT6785.

**Bug yang diperbaiki di `hakios.mtk6785_mali.c` dan `mtkmali6785.h`/`mtkloader.c`:**
1. `PWR_STATUS`/`PWR_STATUS_2ND` tadinya `0x180/0x184` (salah, itu `SPM_TWAM_CURR_STA0/1` di MT6785).
   Sekarang `0x160/0x164`, sesuai `mtk_spm_reg.h` dan `begonia_mali_probe.c`.
2. SPM `POWERON_CONFIG_EN` (`0x000`) belum ditulis sebelum domain dinyalakan. Sekarang ditulis
   `0x0b160001` (project code `0xb16` + `BCLK_CG_EN`), sama seperti begonia di SoC yang sama.
3. `mfg_sel` tadinya ke `mainpll_d5` (parent 3, 218.4 MHz) tanpa bukti VGPU. Sekarang ke `clk26m`
   (parent 0) — clock yang memang sudah berjalan, aman tanpa PLL dan tanpa membaca PMIC. Driver
   memverifikasi hasil read-back (`CLK_CFG_3` parent 0, gate bit 23 clear); loader mencetaknya.
   `mainpll_d5`/`mfgpll` hanya boleh setelah VGPU ≥ 612.5 mV dipastikan.
4. Proteksi bus MFG belum dinormalisasi sebelum power-up. Sekarang SET step 1 (`0x2a8` bit 19–21)
   dan step 2 (`0x2a0` bit 21–22) dulu, tunggu `0x258`/`0x228`, baru power; release tetap setelah
   MFG_TOP. Urutan ini dari `begonia_mali_probe.c` (terukur di MT6785).
5. Tambahan dari panfrost (bukan MT6768): quirk G76 `SC_TLS_HASH_ENABLE` di `GPU_SHADER_CONFIG`
   (`0xf04` bit 17) dan IDVS group size `0xf << 16` di `GPU_JM_CONFIG` (`0xf00`); `hw_issues_g76 = 0`
   jadi tidak ada quirk `SC_LS_*`. Juga fallback hard reset (`GPU_CMD=2`) bila soft reset timeout.
6. Driver kernel menolak menyentuh GPU bila ada domain MFG yang sudah ON (state warisan LK), sama
   seperti probe begonia; loader sudah punya pemeriksaan itu.

**Dari repo Mali-G52 yang berguna (tanpa menyalin konstantanya):**
- Konfirmasi bahwa `JOB_INT_MASK=0` tetap membuat `JOB_INT_RAWSTAT` mencatat: begonia memakai pola
  yang sama (`0x1008=0`, poll `0x1000`) dan job WRITE_VALUE-nya berhasil di MT6785.
- Konfirmasi urutan normalisasi proteksi + power + gate, dan bahwa gate mux di-enable dengan menulis
  bit gate ke register CLR.
- Konfirmasi quirk G76 dari panfrost yang dipin repo itu (`hw_features_g76`, `hw_issues_g76`).
- `PWR_STATUS 0x180/0x184` di repo itu **benar untuk MT6768**, bukan untuk MT6785 — bukti bahwa
  alamat tidak boleh disalin antar-SoC.

**Validasi:**
- `make loader DEVICE=rosemary` → exit 0, `mtkloader.bin` 33.608 B (loader normal; jalur probe
  GPU tidak ikut karena `gpu_probe()` hanya dipanggil di bawah `#if GPU_PROBE`).
- Build probe: `DEVICE=rosemary mtk/loader/build.sh -DGPU_PROBE=1` → exit 0, **25.280 B**; string
  baru (`mfg_sel to clk26m`, `asserting the MFG bus protection`) ada di binary, jadi jalur yang
  diubah benar-benar ikut dikompilasi. Setelah itu loader normal dibangun ulang.
- Driver GPU diaktifkan sementara (`CONFIG_HAKIOS_MTK6785_MALI=y`), `tools/make-kernel.sh -j4` →
  `hakios.mtk6785_mali.o` dan `.cpo` dikompilasi tanpa warning, kernel ter-link (14.836.288 B).
  Setelah itu `.config` dan `hakios-kernel` lama (14.808.280 B) dipulihkan, jadi kernel yang ada
  tetap **tanpa** driver GPU sampai ada bukti runtime.

**Belum:** tidak ada yang dijalankan di HP. GPU tetap tidak diinisialisasi kernel (aturan §5 tip 2).

### 2026-12-06 (uji RAM boot lewat `fastboot boot`: DITOLAK LK, tidak ada partisi ditulis)

**Tujuan:** menjalankan `mtkloader` + payload dari DRAM pada unit fisik, tanpa menulis partisi apa pun
(§4 tahap 7). Hasil: **gagal, dan bukan karena payload** — LK unit ini tidak menjalankan image yang
dikirim lewat `fastboot boot`.

**Image yang diuji:** `xnu-flashed-slot_a.img`, **33.409.024 B** (32.626 KB menurut fastboot), berisi
mtkloader + kernel Android Evolution X asli + payload `XNUP`. Loader dibangun khusus untuk uji ini:
`MENU_DEFAULT_XNU=1` (langsung pilih XNU), `XNU_CORES=1`, `XNU_WDT_SECONDS=0` (watchdog dimatikan),
`XNU_WATCH_SECONDS=300`, `XNU_RETURN_AFTER="45"`, `XNU_EXTRA_ARGS="cpus=1 …"`. Setelah uji, image
di-repack lagi dengan loader normal (`MENU_DEFAULT_XNU=0`, 33.608 B); untuk mengulang uji yang sama
loader harus dibangun ulang dengan flag tersebut.

**Percobaan 1 dan 2 (identik):**
- `Sending 'boot.img' (32626 KB) OKAY [1.018s]`
- `Booting FAILED (usb_read failed: No such device)` — HP langsung melepas USB.
- HP kembali ke Android ±25 detik kemudian. Skenario uji seharusnya membiarkan XNU berjalan 45 detik,
  jadi waktu 25 detik itu saja sudah menunjukkan image tidak pernah dijalankan.
- `console-ramoops` (4.14, `/sys/fs/pstore/console-ramoops`, 262.132 B) hanya berisi log Android lama
  yang berhenti tepat di `reboot,bootloader` pukul 07:45. **Nol baris** dari mtkloader/XNU;
  `plog_reset()`/`out()` tidak pernah jalan.

**Tes kontrol:** `fastboot boot /tmp/stock_boot.img` (boot image stock yang di-trim dari
`backup/boot_a_current.img`, header v2/page 2048 — bukan image kita). Transfer macet di **27.262 KB**
tanpa `OKAY` dua kali, lalu endpoint USB wedge dan perintah berikutnya gagal dengan
`reap_urb(0) failed: urb returned error: Protocol error`. Jadi kegagalan terjadi sebelum kode kita
sempat berjalan, dan bahkan image stock tidak bisa distart dengan cara ini.

**Kesimpulan:**
- `fastboot boot` di rosemary **tidak bisa dipakai** untuk RAM boot. Ini konsisten dengan LK MediaTek
  lain yang menjawab `FAILED (remote: 'unknown command')` (Xiaomi_Kernel_OpenSource issue #2356);
  unit ini gejalanya putus USB, bukan pesan `unknown command`.
- **Belum dipisahkan 100%** apakah penyebabnya LK menolak perintah `boot` atau link USB host↔HP yang
  tidak stabil: tes kontrol juga macet saat transfer, dan host yang dipakai adalah platform-tools
  `fastboot 37.0.1` lewat hub VIA. Yang pasti: image kita tidak pernah jalan (pstore kosong), dan
  jalur ini tidak bisa diandalkan. Pembanding murah sebelum menyimpulkan LK: kabel USB lain, port
  langsung tanpa hub, host lain, `fastboot -v`, dan `dmesg` host saat gagal. Kalau dengan kabel/port/
  host lain tetap putus di `Booting`, barulah LK-nya yang menolak. Jangan mulai dari `fastboot flash`.
- Tidak ada partisi yang ditulis: hanya `fastboot boot`, bukan `fastboot flash`. `boot_a`/`boot_b`,
  `preloader`, `lk`, `nvram`, dan `userdata` utuh.
- Jalur pengganti (belum dipilih, butuh keputusan pengguna): **(a)** uji di slot B yang tidak aktif
  dengan backup + latihan pindah slot, **(b)** BROM/`mtkclient` (di luar repo, tidak menulis partisi
  kecuali diminta), **(c)** flash `boot_a` hanya dengan izin eksplisit dan prosedur pemulihan yang
  sudah diuji.
- `mtk/tools/ramboot.sh` sekarang menolak berjalan tanpa `RAMBOOT_TRY_ANYWAY=1` dan mencetak hasil
  pengukuran ini; jangan mengulang `fastboot boot` tanpa pembanding baru (HP/LK lain atau perbaikan
  yang sudah dibuktikan).

**State tree setelah uji:** `.config` kedua simbol MT6785 tetap mati; `hakios-kernel` 14.808.280 B
(build lama tanpa driver baru); `mtkloader.bin` 33.608 B (normal); `xnu-flashed-slot_a.img`
33.409.024 B (loader normal). Semua perubahan masih belum di-commit. `xnusys`/`root.apfs`/
`system.apfs` belum ada; RAM disk masih `userland/hello`.

**Tindak lanjut:** pengguna menunda uji lanjutan ke **2026-12-07**. Saat HP tersambung lagi: cek
`adb devices -l` / `fastboot devices`, coba pembanding murah (kabel + port langsung tanpa hub +
`fastboot -v` + `dmesg` host), lalu pilih jalur slot B / BROM / `boot_a` dengan izin eksplisit.
Jangan mengulang `fastboot boot` tanpa pembanding itu.

### 2026-12-06 (driver FT5452 + probe GPU MT6785, loader ter-compile)

**Selesai (level source; belum ada yang dijalankan di HP):**
- **Touch FT5452** — `mtk/mt6785/drivers/input/hakios.mtk6785_touch.c` ditulis dari nol. I2C0
  `0x11007000` ala driver V2 MediaTek: FIFO untuk transfer ≤8 byte (register LDO, chip ID),
  **AP-DMA untuk report 62 byte**, WRRD, poll `INTR_STAT`, tanpa interupsi. Daya lewat MT6360
  LDO2 (I2C5 `0x64`, vsel `0x15`, enable `0x11` bit 6, 2.8 V = `0x8a`) dengan CRC8 (poly `0x07`,
  MSB-first, init 0) atas `[addr<<1|rw, reg, data...]`. Reset GPIO2, IRQ GPIO1 (poll 8 ms,
  boot-arg `touch_poll_us`). Report: tulis `0x01`, baca 62 byte, 10 jari × 6 byte dari offset 3;
  koordinat dipetakan ke band `fbfit=3` 750×1624 (kiri 165, atas 388) lalu `hakios_touch_post`.
- **Probe GPU** — `mtk/loader/mtkmali6785.h` + `gpu_probe_6785()` di `mtk/loader/mtkloader.c`,
  dispatch `#if BOARD_MT6785`; `BOARD_MT6785=1` di `devices/rosemary/loader.h`. Enam domain SPM
  (MFG_ASYNC, MFG_TOP 2 bank, SHADER0..3), bus protect dua langkah, `mfg_sel` di `CK_CFG_3`
  (parent 3 = mainpll_d5, gate bit 23 active-low), BG3D di `mfgcfg` `0x13fbf000` CLR `0x008` bit 0.
- **Koreksi dari checkpoint sesi sebelumnya** (dicek ulang ke source vendor):
  1. `mtk_mux_enable_setclr()` menulis `BIT(gate_shift)` ke **CLR** — bit gate mux active-low,
     jadi enable = tulis 1 ke CLR, bukan SET. Yang memakai SET adalah gate infra
     (`clk-gate.c` `mtk_cg_enable`). Dipakai di `clocks_on()` driver touch.
  2. Pull-up pinctrl MT6785: bit = `1u << (3 + pin%32)`, offset grup `0x080 + (pin/32)*0x10`,
     SET/CLR di `+0x4`/`+0x8` (PU `0x080`, PD `0x060`), sesuai `pinctrl-mt6785.c`.
- **Config**: `mtk/mt6785/configs/mt6785.config` menambah
  `# CONFIG_HAKIOS_MTK6785_MALI is not set` dan `# CONFIG_HAKIOS_MTK6785_TOUCH is not set`
  (kode ada, sengaja belum masuk kernel sampai RAM boot terbukti). `devices/rosemary/device.conf`:
  touch dan gpu dari `missing` → `partial ... driver written, not yet run`.
- **Build**: loader rosemary normal **33.608 B**; dengan `-DGPU_PROBE=1` **24.696 B** — image
  probe-only, karena jalur `#if GPU_PROBE` di `mtkloader_main` selalu `chain_android()` setelah
  probe, sehingga `run_xnu`/`build_device_tree` di-drop compiler. Keduanya exit 0 tanpa warning.
- **Validasi build kernel**: `tools/hakios-device.py check rosemary` → "all hold together";
  `make rosemary_defconfig` + `make config` → `mtk6785_mali`/`mtk6785_touch` "left out". Dengan
  kedua simbol di-enable sementara, `tools/make-kernel.sh -j8` mengompilasi
  `hakios.mtk6785_touch.o` dan `hakios.mtk6785_mali.{o,cpo}` **tanpa error**; link pertama gagal
  `duplicate symbol hakios_mali_surface_drawn` karena `drivers/core/hakios.stubs.cpp` belum ikut
  memeriksa `HAKIOS_MTK6785_MALI` — guard-nya diperbaiki (sekarang sejajar dengan
  `hakios.stubs.c`), lalu build kedua sukses (hanya check_all_exports yang memang gagal di
  konfigurasi ini). `hakios-kernel` hasil uji 14.836.584 B; `.config` dan `hakios-kernel` lama
  (14.808.280 B) dipulihkan setelah validasi, jadi kernel yang ada tetap tanpa kedua driver.
- §7.7 dikoreksi: `mfg_dfp_60` ada di `0x13020000` (bukan `0x13000000`); `mfgcfg@13fbf000`
  adalah blok gate BG3D. §7.4 menambah baris unit rosemary (FT5452 dari log kernel HP).

**Belum / gagal:**
- HP belum tersambung lagi (`adb devices` kosong): RAM boot dan `ramboot.sh` belum dijalankan.
- `xnusys`/`root.apfs`/`system.apfs` masih belum ada; commit semua perubahan belum dibuat.

### 2026-12-06 (ramoops 4.14: zona console terukur, loader di-rebuild)

- **Koreksi versi kernel**: ROM terpasang memakai **4.14.332-perf**, sedangkan source yang diberikan
  dan dipakai untuk DTS adalah `lineage-24.0` (**4.19.325**). Untuk ramoops dipakai branch
  **`lineage-23.0`** (**4.14.356**, branch 4.14 proyek ini; `lineage-20` = 4.14.326 juga cocok).
  Layout dan nama file pstore berbeda (§7.9.2).
- Konfirmasi dari `/proc/cmdline` + `/proc/iomem`: dump 79×4K di `0x4d010000`, console
  `0x4d05f000`, bconsole `0x4d09f000`, ftrace `0x4d0df000` (8×0x200), pmsg `0x4d0e0000`.
  4.14 `ram.c` mengurangi `console_size * 2`; 4.19 hanya sekali. 4.14 `inode.c` menamai cprz
  `console-ramoops` (bukan `console-ramoops-0`).
- `devices/rosemary/loader.h`: `BOARD_RAMOOPS_CONSOLE=0x4d05f000` (cprz),
  `BOARD_RAMOOPS_CONSOLE_SIZE=0x40000`, `BOARD_RAMOOPS_PMSG=0x4d0e0000`,
  `BOARD_RAMOOPS_PMSG_SIZE=0x10000`.
- Loader rosemary naik dari 14.616 B jadi **33.608 B** karena jalur plog/save_log sekarang ikut
  dikompilasi; masih jauh di bawah `CHAIN_OFFSET` `0x40000`.
- `xnu-flashed-slot_a.img` di-rebuild: **33.409.024 B**; ramdisk/DTB/cmdline tetap identik dengan
  `boot_a` Evolution X; payload `XNUP` di `0x2141010` identik dengan `build-payload.bin`.
- Tool yang membaca pstore (`xnu-cycle.sh`, `gpu-probe.sh`, `msdc-test.sh`, `touch-probe.sh`)
  sekarang mencoba `console-ramoops-0` **dan** `console-ramoops`, supaya 4.19 dan 4.14 sama-sama
  terbaca.
- `/sys/fs/pstore` kosong pada boot normal: file pstore hanya dibuat saat registrasi bila zona
  berisi data valid. Itu bukan kegagalan; data dari loader baru ada setelah `fastboot boot`.

### 2026-12-06 (data DRAM terukur + loader rosemary)

**Selesai:**
- HP terhubung via ADB (`D6K7PZ9HNNT8TCBU`, Evolution X Android 13, `rosemary`, slot `_a`); root
  KernelSU bekerja (`adb shell su -c id` → `uid=0 ... context=u:r:ksu:s0`). Semua pembacaan read-only;
  tidak ada partisi yang ditulis dan tidak ada `fastboot flash` (sesuai permintaan pengguna: besok).
- Data memori diambil (§7.9.1): DT `memory/reg = <0x0 0x40000000 0x0 0x100000000>` (4 GiB),
  `MemTotal 3668296 kB`, `/proc/iomem` System RAM `c0000000-ffcfffff` (`0x3fd00000`) dan
  `ffe00000-13fffdfff`, lubang `ffd00000-ffdfffff`. Cmdline runtime menunjukkan
  `androidboot.verifiedbootstate=orange` (unlocked, meski `getprop ro.boot.flash.locked=1`),
  `androidboot.slot_suffix=_a`, dan `ramoops.mem_address=0x4d010000 mem_size=0xe0000`.
- `devices/rosemary/loader.h`: `BOARD_XNU_MEM_SIZE` diisi `0x3fd00000` (window
  `0xc0000000`–`0xffcfffff`), sumber dan alasannya ditulis di komentar. `BOARD_RAMOOPS_*` tetap 0.
- `mtk/loader/font8x16.h` dibuat di Linux dari Noto Sans Mono Bold 13 px via Pillow (mesin ini tidak
  punya `swift`): 95 glyph ASCII 0x20–0x7e, 8×16, MSB kiri. File tetap di-`.gitignore`
  (`mtk/.gitignore`).
- `mtk/loader/build.sh`: tambah `-fno-stack-protector`. Clang 23 Arch menyalakan stack protector
  secara default dan loader freestanding tidak punya `__stack_chk_fail`.
- **Loader berhasil dibangun**: `make loader DEVICE=rosemary` → `mtk/loader/mtkloader.bin`,
  **14.616 byte**, exit 0.
- **Boot image RAM-boot siap (belum di-flash)**: `make hello` → `userland/hello` 16.528 B (Mach-O arm64);
  `make payload RAMDISK=userland/hello` → `build-payload.bin` 14.824.968 B (kernel 15 MB + hello).
- `boot_a` yang sedang terpasang ditarik **read-only** lewat KernelSU
  (`dd if=/dev/block/by-name/boot_a`) ke `backup/boot_a_current.img`, 64 MB,
  sha256 `1ea6e71efb857c030a979a87680055979205eb6b46b3e220564c29f7f60bb2ee` (cocok antara HP dan host).
  Header: v2, page 2048, kernel load `0x40080000` size `12.312.485`, ramdisk `0x47c80000` size
  `15.440.284`, dtb `159.169` di `0x41f78000`, cmdline `bootopt=64S3,32N2,64N2 buildvariant=userdebug`,
  ROM `evolution_rosemary-userdebug 13 TQ3C.230901.001.B1`.
- **Temuan**: kernel Evolution X di `boot_a` adalah **gzip + FDT tempelan** (gzip 12.153.380 byte,
  FDT `d0 0d fe ed` 159.105 byte; header `kernel_size` mencakup keduanya). `gzip.decompress()` gagal
  karena FDT dianggap member gzip kedua. `mtk/tools/chainboot.py` diperbaiki: dekompresi member
  pertama dengan `zlib.decompressobj`, FDT tempelan disalin apa adanya setelah stream gzip baru
  (dan divalidasi harus FDT; data lain = tolak).
- **`xnu-flashed-slot_a.img` jadi**: 33.396.736 B (31,9 MiB) — mtkloader 14.616 B di awal, Android
  Image 34.607.120 B di `0x40000`, payload `XNUP` di `0x2141010`, gzip baru 17.632.552 B + FDT
  159.105 B, `image_size` `0x3000000`. Verifikasi: ramdisk/DTB/cmdline **identik** dengan `boot_a`
  asli; `res2` = panjang Image; payload di offset `res3` byte-identik dengan `build-payload.bin`.
  Ukuran masih di bawah partisi boot 64 MB dan bahkan di bawah cek default `chainboot.py` 32 MiB.
- Catatan: `userland/root.apfs` dan `system.apfs` (userland Darwin) tetap belum ada; uji RAM boot
  pertama memakai `hello` sebagai RAM disk (mockfs), bukan Darwin.
- `AGENTS.md` §7.9 tabel + §7.9.1 + §11 diperbarui dengan angka terukur.

**Belum / gagal:**
- Belum ada `fastboot flash`/`fastboot boot` (diminta besok). `xnu-flashed-slot_a.img` siap di RAM.
- `userland/root.apfs`/`system.apfs` belum bisa dibuat tanpa IPSW Darwin 16.5.
- `xnusys` belum dibuat; `ramoops`/marker/`pram` masih 0, jadi log XNU hanya layar/UART.
- Uji RAM boot belum dilakukan.

### 2026-12-06 (perbaikan error compile kernel)

Build `make kernel` berhenti di dua objek; keduanya diperbaiki dan **masing-masing objek sudah
dikompilasi ulang dengan bersih** (bukan build penuh). Belum ada kernel hasil link.

- `mtk/mt6785/drivers/storage/hakios.mtk6785_ufs.c`:
  - variabel counter `ufs_read_blocks` diganti `ufs_blocks_read` supaya tidak bentrok dengan fungsi
    `ufs_read_blocks()` (error: redefinition as different kind of symbol).
  - `pmap_find_phys()` dideklarasikan lokal (`extern ppnum_t pmap_find_phys(pmap_t, addr64_t)`)
    karena `osfmk/arm/pmap/pmap.h` tidak termasuk header yang di-export untuk driver. `pmap_extract`
    adalah nama x86_64 dan tidak punya implementasi arm64. Deklarasi disalin apa adanya dari
    `osfmk/arm/pmap/pmap.h:500`; implementasinya `osfmk/arm/pmap/pmap.c:6575`.
- `iokit/bsddev/IOKitBSDInit.cpp`: `uint32_t ufsRoot` dipindah ke atas blok eMMC, sebelum `goto
  iofrootx` pertama (C++ tidak boleh melompati inisialisasi variabel). `xnu/hakios.patch` ikut
  diubah, hunk `@@ -762,10 +770,55 @@` menjadi `54` baris baru; validator hunk melaporkan 0 ketidakcocokan.
- Verifikasi: kedua objek (`hakios.mtk6785_ufs.o`, `IOKitBSDInit.cpo`) dikompilasi langsung lewat
  makefile objek hasil generate dengan `CURRENT_ARCH_CONFIG`, `CURRENT_KERNEL_CONFIG`,
  `CURRENT_MACHINE_CONFIG=BCM2837`, dan `ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64`
  (tanpa yang terakhir, `-arch arm64e` mengaktifkan `__ptrauth` yang tidak dipahami clang 23 host).
- **`make kernel JOBS=4` berhasil**: `make-kernel: built: hakios-kernel`, 15 MB,
  `Mach-O 64-bit arm64 executable, flags:<NOUNDEFS|PIE>`. Exit status 2 hanya dari
  `check_all_exports`/symbolset Apple (seperti yang didokumentasikan `tools/make-kernel.sh`), bukan
  error compile/link. `nm` pada `mach.development.bcm2837.unstripped` menunjukkan
  `_hakios_mtk_ufs_root`, `_hakios_mtk_ufs_devfs`, dan `_hakios_mtk_keys_init` ikut ter-link.
- **Belum**: payload + boot image, pemilihan `BOARD_XNU_MEM_SIZE` (butuh data DRAM dari HP), dan uji
  RAM boot.

### 2026-12-05 (boot.img + dtbo.img stock)

**Selesai:**
- Mencari ROM MIUI stock di drive eksternal: `/mnt/gacor/Rom/rosemary_p_tw_global_images_V14.0.9.0.TFFTWXM_20250114.0000.00_13.0_tw_f46be01aec.tgz` (5.3 GB), lalu mengekstrak hanya `images/boot.img`, `images/lk.img`, dan `images/dtbo.img` ke `/tmp/opencode/rosemary-boot/`. **Semua hasil ekstrak dihapus lagi** setelah dibaca (permintaan pengguna: penyimpanan hampir penuh).
- `unpack_bootimg` pada `boot.img` stock: header **v2**, page size **2048**, kernel `0x40080000` (11899011 B), ramdisk `0x47c80000` (21980136 B), DTB `0x4bc80000` (168893 B), cmdline `bootopt=64S3,32N2,64N2 buildvariant=user`, OS `12.0.0` patch `2024-12`, ukuran file 64 MB. **Tip 3 terjawab**: nilai `BoardConfig.mk` cocok dengan image stock.
- DTB stock di-`dtc`: root `model = "MT6785"` (tanpa nama board), `memory` `0x40000000`+`0x3e605000` (berakhir di `0x7e605000` = fb LK), `reserved-memory` delapan zona MediaTek, **tanpa** `ramoops`/`pstore`/`pram`; `chosen` hanya `bootargs` + `kaslr-seed`.
- DTBO stock diparse manual (header big-endian, 1 entry, 50448 B) dan di-`dtc`: fragment@8 menambal `chosen` dengan ``atag,videolfb-fb_base_l = "~`P"`` (`0x7e605000`), `fps = 0x1770`, `vramSize = 0x17e8000`, `nt35695_fhd_dsi_cmd_truly_rt5081_drv`. Touch Goodix GT9885 (`0x5d`) **dan** FocalTech (`0x38`) sama-sama `okay` di I2C0.
- `AGENTS.md` §7.3, §7.4, §7.9 diperbarui dengan hasil verifikasi dan sumbernya.

**Masih belum:**
- Belum ada `fastboot`/`adb` device terpasang saat itu, jadi RAM boot belum bisa dicoba.
- Ukuran DRAM sebenarnya dan peta memory yang ditambal LK belum diketahui (harus dibaca dari HP).
- Build kernel XNU belum mungkin: `xnu-src/` tidak ada, Theos + `iPhoneOS16.5.sdk` juga tidak ada di mesin ini; `prebuilt/hakios-kernel` adalah build `DEVELOPMENT_ARM64_BCM2837` (bukan MT6785).

### 2026-12-05

**Selesai:**
- Menambahkan link upstream asli: `oosexgang/hakios-xnu-kernel` (branch `mtk`).
- Membuat `mtk/mt6785/soc.conf`.
- Membuat `mtk/mt6785/configs/mt6785.config` (driver MT6785: `MTK6785_UFS`, `MTK6785_KEYS`; semua driver
  Qualcomm/MT6768/MT6833/QEMU dimatikan).
- Membuat `devices/rosemary/device.conf` (status jujur: semua `partial`/`missing`, belum diuji).
- Membuat `devices/rosemary/configs/rosemary_defconfig` dan `rosemary.config`.
- Mendaftarkan `soc mt6785` + `device rosemary` di `devices/manifest.conf`.
- Membuat `mtk/mt6785/drivers/input/conf` + `hakios.mtk6785_keys.c` (keypad 0x10010000, MT6359 TOPSTATUS
  0x2a bit 1; hanya baca, tidak menulis PMIC).
- Membuat `mtk/mt6785/drivers/storage/conf` + `hakios.mtk6785_ufs.c` (UFSHCI read-only, GPT scan,
  `xnusys`; menolak write).
- Menambahkan dukungan `ufs_root=1` di `xnu/hakios.patch` dan deklarasi di `xnu/files/bsd/sys/hakios.input.h`.
- Update stub `drivers/core/hakios.stubs.c` agar tidak bentrok saat driver MT6785 dibangun.
- Loader: `mtk/loader/board.h` per-device, `devices/rosemary/loader.h`, OVL0/FB/panel rosemary,
  `display_find()` menerima pitch > 4096, `display_alpha_off()` tidak menulis mutex jika tidak ada.
  Header device di-include **sebelum** default X6826B, jadi nilai device menang tanpa warning
  `-Wmacro-redefined`.
- Loader: kode yang belum berlaku di rosemary dijaga makro dan menjadi no-op, bukan tebakan:
  `BOARD_RAMOOPS_CONSOLE=0`/`BOARD_RAMOOPS_PMSG=0` (tidak menulis pstore), `BOARD_MARKER_PA=0`
  (tanpa marker warm reset), `BOARD_PANIC_LOG_SIZE=0` (tanpa node `pram`, tanpa memset DRAM),
  `BOARD_TOUCH_TCM=0` (tanpa firmware TCM/`touchfw.h`), `BOARD_BIG_CORES_CLOCK=0` (tidak menyentuh
  ARMPLL_CON1 dengan tabel OPP MT6768). `BOARD_XNU_MEM_SIZE=0` membuat `run_xnu()` menolak dengan
  pesan di layar, bukan memberi XNU memori yang mungkin bukan miliknya.
- `display_find()` memeriksa layer 0 **dan** layer 1 OVL0 (di MT6785 LK bisa meninggalkan gambar di
  salah satunya); `display_alpha_off()` hanya mematikan layer ekstra/mutex bila board mengizinkannya.
- `MiniIOMobileFramebuffer.cpp`: `fb_flip` memakai OVL0/FB MT6785.
- `mtk/tools/ramboot.sh`: boot dari RAM (`fastboot boot`), tidak menulis partisi.
- `.gitignore`: mengecualikan `devices/rosemary/` supaya ikut ter-track.
- **Vendor tree diterima dan di-clone** dari
  https://github.com/sorumstylXjava/proprietary_vendor_xiaomi_rosemary (`lineage-24.0`, 716 MB di
  GitHub, 895 MB di disk) ke `/home/java/vendor-rosemary` (di luar repo, tidak di-commit).
- **Temuan dari vendor tree:**
  - Touch memakai dua supplier: Goodix `goodix-gtx8@5d` (compatible `goodix,gt9885`, driver family
    `gt9886`) **dan** FocalTech `touch@0` di `0x38`; keduanya `status = "okay"` di DTS. Firmware
    vendor: `gt9886_firmware_6785a4.bin` / `6785ae.bin`, cfg `gt9886_cfg_6785v96.bin` / `v99.bin` /
    `gt9885v1.bin`, `goodix_firmware.bin`, `goodix_cfg_group.bin`, `focaltech_ts_fw_samsung.bin`.
  - WiFi/BT: MT6631 dengan `soc1_0_ram_wifi_2a_1_hdr.bin`, `soc1_0_ram_bt_2a_1_hdr.bin`,
    `soc1_0_patch_mcu_2a_1_hdr.bin`, `WIFI_RAM_CODE_soc1_0_2a_1.bin`, `WMT_SOC.cfg`, `BT_FW.cfg`.
  - Audio: AW87xxx PID `0x59`/`0x5a` + `aw87xxx_vmax_*.bin`; haptic AW8622.
  - Panel: dua PQ XML `dsi_panel_k7_44_0e_0b_fhdp_video_mi.xml` dan `..._06_0b_...` — nama file
    menyebut video mode, sedangkan `atag,videolfb-lcmname` cmd mode; belum disimpulkan.
  - Tidak ada alamat ramoops/pstore di vendor tree (itu ada di DTS kernel stock, bukan blob).

**Review driver MT6785 terhadap implementasi begonia yang sudah diukur (2026-12-05):**

UFS (`mtk/mt6785/drivers/storage/hakios.mtk6785_ufs.c` vs
`/tmp/opencode/begonia/kernel/bsd/dev/begonia_ufs.c`):
- **Bug diperbaiki:** `su.bmajor`/`su.cmajor` dulu nol (BSS), sedangkan `hakios_mtk_ufs_root()`
  memperlakukan `bmajor >= 0` sebagai “sudah siap”. Panggilan pertama mengembalikan `makedev(0,0)`
  sebelum apa pun dipetakan. Sekarang diinisialisasi `-1`, seperti `emmc_bmajor` di driver MT6768.
- **Ukuran blok tidak lagi ditebak 4096:** driver mengirim SCSI `READ CAPACITY(10)` (`0x25`, wajib di
  UFS) dan memakai block length yang dilaporkan unit; hanya 512 atau 4096 yang diterima, selain itu
  ditolak dengan pesan. CDB yang diizinkan tetap read-only: `0x00`, `0x03`, `0x25`, `0x28`.
- GPT header divalidasi (signature, `header_size` 92..block size, `my_lba == 1`) dan jumlah entry
  dibatasi; partisi `xnusys` dicari hanya di GPT itu.
- `buf_setresid()` dipasang di awal strategy; data disalin lewat `buf_map()`/`buf_unmap()` karena
  filesystem bisa menyerahkan page tanpa alamat kernel (sama seperti driver begonia).
- `physio()` memakai `minphys`, bukan fungsi ukuran device (versi lama membatasi tiap I/O 512 byte).
- Driver dipecah menjadi `mtk6785_ufs_init()` + `hakios_mtk_ufs_root()`; `hakios_mtk_ufs_devfs()`
  memanggil init sendiri sehingga `/dev/ufs0` dan `/dev/rufs0` ada walau `ufs_root=1` tidak dipakai.

Tombol (`mtk/mt6785/drivers/input/hakios.mtk6785_keys.c` vs
`/tmp/opencode/begonia/kernel/bsd/dev/begonia_buttons.c`):
- `wr()` sekarang diikuti `dsb sy`, seperti begonia.
- `pmic_read()` menunggu wrapper benar-benar idle sebelum menulis `WACS2_CMD`: FSM WACS2 idle **dan**
  bit 22 `WACS2_RDATA` (`GET_SYS_IDLE2`) set. Bit 22 bukan bit FSM; namanya dikonfirmasi dari
  `drivers/misc/mediatek/pmic_wrap/mt6768/pwrap_hal.h` di kernel MT6785 vendor
  (`#define GET_SYS_IDLE2(x) ((x>>22) & 0x1)`). Tanpa bit itu, pembacaan PMIC dilewati dan tombol
  power tidak akan terdeteksi.

Semua di atas tetap **belum diuji di HP**; yang berubah hanya kesesuaian dengan implementasi MT6785
yang sudah diukur, bukan bukti bahwa rosemary sudah berjalan.

**Validasi yang dijalankan:**
- `tools/hakios-device.py check rosemary` → `1 repositories checked (rosemary), all hold together` (exit 0).
- `make rosemary_defconfig` → `.config` dibuat dari `common_defconfig` + `mt6785.config` +
  `rosemary.config` + `rosemary_defconfig`; `kernel.ver=2.1.13-hakios-darwin22.5-mt6785-gc24467f3-dirty`
  (suffix `-dirty` karena perubahan belum di-commit).
- `make config` → driver yang dibangun: `mtk6785_keys`, `mtk6785_ufs`; boot-args
  `cpus=4 fb_flip=1 fbfit=3 buttons=2 fbscale=2`; `CONFIG_CPUS=4` (core 0 A55, dua A76, satu A55;
  core watcher tetap di luar XNU, sesuai `core_order` loader). `firmware wanted from the phone: none`.
- Compile loader rosemary:
  `clang --target=aarch64-linux-gnu -ffreestanding -nostdlib -fno-builtin -mgeneral-regs-only -mstrict-align -Os -Wall -Wextra -DDEVICE=rosemary -Idevices/rosemary -I/tmp/opencode/loader-stub -c mtk/loader/mtkloader.c`
  → exit 0, **nol warning**. `font8x16.h` sumber asli butuh `swift` (tidak terpasang), jadi compile
  memakai stub 95 glyph di `/tmp/opencode/loader-stub/` (bukan bagian repo).
- Compile loader X6826B tanpa `DEVICE` (regresi) → exit 0; dua warning lama `touch_clk_cfg2` /
  `touch_clk_cfg2_seen` (hanya dibaca jalur `TOUCH_PROBE`, default 0), bukan dari perubahan ini.
  `touchfw.h` juga stub di `/tmp/opencode/loader-stub/`.
- `bash -n mtk/loader/build.sh mtk/tools/ramboot.sh` → sintaks OK.
- `PLACEHOLDER=1 xnuloader/mkidentity.sh` → `xnuloader/identity.h` placeholder (tanpa data Apple;
  cukup untuk compile, tidak untuk Darwin). File ini di-`.gitignore`.

**Belum / gagal:**
- Belum ada build kernel penuh (butuh `xnu-src/` + toolchain; belum dijalankan).
- Belum ada test di HP.
- ~~`boot.img` stock rosemary belum ada, jadi base/offset/page size belum diverifikasi (tip 3).~~ —
  **selesai 2026-12-05**: header v2, page size 2048, base/offset cocok (§7.9).
- Blob vendor sudah ada di disk tetapi **belum diintegrasikan** ke build/port (HakiOS tidak memakai
  Android build; firmware harus dibaca dari `userland`/loader saat driver touch/WiFi ditulis).
- Touch/audio/CONNSYS/CCI/battery/Mali belum ditulis.

---

## 12. Yang Masih Dibutuhkan dari Pengguna

1. ~~**Vendor tree** `vendor/xiaomi/rosemary` (link repo)~~ — **sudah diberikan**:
   https://github.com/sorumstylXjava/proprietary_vendor_xiaomi_rosemary (`lineage-24.0`), di-clone ke
   `/home/java/vendor-rosemary`. Isi penting sudah dicatat di §6.1. **Jangan commit blob-nya.**
2. ~~**`boot.img` stock rosemary** (atau dump partisi `boot_a`)~~ — **sudah diberikan**: diekstrak dari
   ROM MIUI 14.0.9.0.TFFTWXM di `/mnt/gacor/Rom`. Header v2, page size 2048, base/offset terverifikasi
   (§7.9). File hasil ekstrak sudah dihapus; kalau perlu diulang, ekstrak lagi dari `.tgz` itu.
3. ~~**`lk.img` / preloader dump**~~ — `lk.img` sudah diekstrak dan disimpan sementara; belum dianalisis
   dalam-dalam, dan hasil ekstraknya sudah dihapus. Preloader dump masih opsional.
4. ~~**Hasil `fastboot getvar all`** dan konfirmasi slot aktif (`a`/`b`) sebelum uji RAM boot.~~
   — **selesai 2026-12-06**: `current-slot a`, `slot-count 2`, `slot-retry-count a/b 1`,
   `slot-successful a/b yes`, `slot-unbootable a/b no`, `unlocked yes`, `secure no`;
   `boot_a` = Evolution X, `boot_b` = OrangeFox; detail di §7.9.3.
5. ~~Konfirmasi apakah HP sudah unlock bootloader dan `fastboot boot` diizinkan (A/B MTK kadang menolak).~~
   — **terjawab 2026-12-06**: bootloader unlocked (`androidboot.verifiedbootstate=orange`), tetapi
   `fastboot boot` **tidak berhasil** di unit ini (USB putus saat `Booting`, pstore tanpa baris
   loader; §11). Penyebab LK vs link USB belum dipisah.
   Yang dibutuhkan sekarang: **pilihan jalur boot pertama pengganti** — (a) uji slot B yang tidak aktif,
   (b) BROM/`mtkclient`, atau (c) flash `boot_a` dengan izin eksplisit. Jangan ulangi `fastboot boot`
   tanpa pembanding baru.
6. ~~**Akses HP via ADB** untuk membaca ukuran DRAM sebenarnya dan peta memory LK:
   `cat /proc/iomem`, `cat /proc/meminfo`, `getprop ro.boot.slot_suffix`, `getprop ro.boot.ddr_size`
   (kalau ada), `cat /proc/cmdline`. Ini yang menentukan `BOARD_XNU_MEM_SIZE` dan zona log/panic.~~
   — **selesai 2026-12-06**: DRAM 4 GiB, window XNU `0xc0000000`+`0x3fd00000`, zona ramoops
   terukur (§7.9.1, §7.9.2).
7. **Build kernel**: `xnu-src/` (XNU 8796.121.2) dan toolchain Theos + `iPhoneOS16.5.sdk`. Tanpa ini
   `fastboot boot` hanya bisa memuat loader diagnostik, bukan Darwin.

### 12.1 Bahan unduhan untuk build kernel (mode offline)

PC ini **tidak perlu** internet kalau bahan-bahan di bawah diunduh di tempat lain lalu disalin. Ukuran
total ±250–400 MB (XNU adalah yang terbesar). Simpan file **apa adanya** (jangan diekstrak di HP), taruh
di satu folder, misalnya `~/Downloads/xnu-bahan/`.

| # | File | Ukuran | Link |
|---|---|---|---|
| 1 | `xnu-8796.121.2.tar.gz` | ±120–180 MB | https://github.com/apple-oss-distributions/xnu/archive/refs/tags/xnu-8796.121.2.tar.gz |
| 2 | `hfs-627.100.6.tar.gz` | ±2 MB | https://github.com/apple-oss-distributions/hfs/archive/refs/tags/hfs-627.100.6.tar.gz |
| 3 | `iOSToolchain-x86_64.tar.xz` | 82.2 MB | https://github.com/L1ghtmann/llvm-project/releases/latest/download/iOSToolchain-x86_64.tar.xz |
| 4 | `iPhoneOS16.5.sdk.tar.xz` | 16.6 MB | https://github.com/theos/sdks/releases/latest/download/iPhoneOS16.5.sdk.tar.xz |
| 5 | `MacOSX13.3.sdk.tar.xz` | 56.4 MB | https://github.com/joseluisq/macosx-sdks/releases/download/13.3/MacOSX13.3.sdk.tar.xz |
| 6 | `AvailabilityVersions-5d9baee.tar.gz` | 0.2 MB | https://github.com/apple-oss-distributions/AvailabilityVersions/archive/5d9baee345b3bc72b26c71adc65f94f2d5e9ced2.tar.gz |
| 7 | `libdispatch-a641558.tar.gz` | 3.6 MB | https://github.com/apple-oss-distributions/libdispatch/archive/a641558f447659d90ad002ef0ee6f0212273fbfc.tar.gz |
| 8 | `libpthread-a6c70ca.tar.gz` | 0.8 MB | https://github.com/apple-oss-distributions/libpthread/archive/a6c70ca0e544347a0377babf748f831577ec24f9.tar.gz |
| 9 | `bootstrap_cmds-f337e60.tar.gz` | 0.5 MB | https://github.com/markmentovai/bootstrap_cmds/archive/f337e600741638896fb6056ce87c6479f74b89a3.tar.gz |
| 10 | `tcsh-b7db079.tar.gz` | 5.3 MB | https://github.com/tcsh-org/tcsh/archive/b7db07931546178c4cb2542b5fc850c483628ed5.tar.gz |
| 11 | `unifdef-08d12cd.tar.gz` | 0.6 MB | https://github.com/fanf2/unifdef/archive/08d12cd3059fe072929ea001ad9833f5487fd355.tar.gz |

Catatan:
- Nomor 1–2 adalah sumber kernel; nomor 3–4 adalah toolchain + SDK; nomor 5 hanya untuk header
  DriverKit; nomor 6–11 di-fetch `xnu-deps/setup.sh` (commit-nya sudah dipatok, jadi versi `main`
  terbaru tidak dipakai).
- `xnu-env.sh` saat ini masih menunjuk path `/home/ankit/...` milik penulis asli; itu akan disesuaikan
  sebelum build (tidak perlu diunduh).
- Repo `theos/theos` sendiri tidak wajib untuk build kernel — yang dipakai hanya
  `$THEOS/toolchain/linux/iphone` dan `$THEOS/sdks/iPhoneOS16.5.sdk`.
- Host tools yang sudah ada di mesin ini: `git curl tar xz make gcc clang flex bison m4 perl python3
  autoconf automake`, plus `ncurses`/`libtinfo` (Arch Linux). Tidak ada paket tambahan yang perlu
  diunduh.
- Spesifikasi mesin: 4 core, RAM 7.7 GB (≈4 GB tersedia), disk bebas 44 GB — cukup; build sebaiknya
  `-j3` supaya tidak kehabisan RAM. Build butuh kira-kira 2–4 GB ruang tambahan.

---

## 13. Perintah Build & Validasi

```sh
# cek struktur device + SoC + config
tools/hakios-device.py check rosemary

# buat .config dari common_defconfig + mt6785.config + rosemary.config
make rosemary_defconfig

# lihat hasil: driver yang dibangun dan boot-args yang dihasilkan
make config

# build kernel (butuh xnu-src dan toolchain; lihat docs/getting-started/building.md)
make kernel

# loader untuk rosemary (DEVICE diteruskan ke mtk/loader/build.sh)
make loader DEVICE=rosemary

# payload + boot image (butuh Android boot.img stock)
make boot-image DEVICE=rosemary ANDROID_BOOT=/path/to/boot.img

# UJI RAM BOOT: lewat `fastboot boot` SUDAH DITOLAK LK rosemary (2026-12-06, §11).
# Script tetap ada untuk HP MTK lain yang mengizinkannya; di rosemary jangan diulang tanpa
# pembanding baru. Untuk mencoba lagi dengan sadar: RAMBOOT_TRY_ANYWAY=1.
HAKIOS_SERIAL=<serial> mtk/tools/ramboot.sh
```

**Aturan keselamatan:** jangan `fastboot flash` sebelum boot pertama terbukti dan log dari pstore sudah
dibaca. Jangan menulis `boot_a`/`boot_b`, `preloader`, `lk`, `nvram`, `nvdata`, `persist`, atau `userdata`
sampai ada backup dan prosedur pemulihan yang diuji.

**Khusus rosemary:** `fastboot boot` **tidak berfungsi** di unit ini — HP menerima transfer lalu memutus
USB saat `Booting`, dan pstore tidak berisi satu baris pun dari mtkloader (§11). Kegagalan transfer
bukan alasan untuk langsung `fastboot flash`: jalur berikutnya harus dipilih eksplisit (slot B,
BROM/`mtkclient`, atau `boot_a` dengan izin pengguna) dan disertai backup serta langkah pemulihan.

---

## 14. Keselamatan & Legal

- XNU adalah APSL 2.0; driver MediaTek di repo ini MIT. Pertahankan notice saat menyalin.
- Userland Darwin 16.5 harus berasal dari IPSW milik pengguna. Jangan redistribusikan firmware Apple/vendor.
- Jangan commit blob proprietary (touch firmware, CONNSYS, audio DSP, modem) ke repo.
- UFS driver **hanya baca**. Satu-satunya kode yang boleh menulis ke HP adalah `drivers/storage/hakios.ufs.c`
  (Qualcomm) dengan `ufs_write=1`, dan itu tidak dipakai di MT6785 sampai ada prosedur yang terbukti.
- Jangan pernah menulis ke `preloader`, `lk`, `nvram`, `nvdata`, `persist`, `seccfg`, `otp`, atau `proinfo`.

---

## 15. Catatan untuk Agen Berikutnya

1. Baca ulang §1 dan §5 sebelum menambah register baru.
2. Setiap register baru: tulis sumbernya (file + nama node) di komentar kode dan di tabel §7.
3. Jangan menyalin driver MT6833; kalau butuh pola, pakai `mtk/mt6768/` atau `ios-begonia`.
4. Jangan mengaktifkan `CONFIG_HAKIOS_MALI` di config MT6785.
5. Jangan menambahkan `ufs_write`/`B_WRITE` ke driver MT6785.
6. Setelah ada log boot rosemary, update §3 dan `devices/rosemary/device.conf` dengan status sebenarnya.
7. **Jangan mengulang `fastboot boot` di rosemary.** Sudah dicoba 2× pada 2026-12-06 dan LK selalu
   memutus USB saat `Booting`; tes kontrol dengan image stock juga gagal. Butuh jalur lain yang
   disetujui pengguna (§11, §12 item 5).
8. Saat mengubah status boot, jangan menulis "works" untuk rosemary kecuali ada log dari HP itu
   sendiri (pstore/layar/UART), sesuai aturan di bagian atas dokumen ini.
