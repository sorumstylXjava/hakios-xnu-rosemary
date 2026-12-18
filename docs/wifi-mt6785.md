# Wi-Fi on MT6785 (rosemary): what XNU must own before any firmware runs

Read from the vendor kernel `lineage-23.0` (`a5f47f1e…`), `drivers/misc/mediatek/connectivity/common/common_main/`.
This page records only what that source says and what the phone has shown; nothing here has been
run past the AP power switch.

## Proven on the phone (2026-12-11)

The isolated AP switch round trip passes, run from the loader with the kernel's own code:

| Step | Before | After |
|---|---|---|
| SPM `CONN_PWR_CON` `0x320` | `0x12` (ISO + CLK_DIS) | `0x12` |
| SPM power status `0x160/0x164` | `0x434d / 0x4d` (CONN bit 1 clear) | `0x434d / 0x4d` |
| Bus protection request/ack, bank 0 | `0x0 / 0x40000` | `0x46000 / 0x46000` |
| Bus protection request/ack, bank 1 | `0x0 / 0x400` | `0x400 / 0x400` |
| MCU reset (`TOPRGU+0x18`) | released (`0x0`) | released (`0x0`) |

`CYCLE test: ok`, `CYCLE cleanup: ok`. An acknowledgement is not a request: the boot chain leaves
bits 18 and 10 acknowledged without ever requesting them, so the run sets 13|18, 14 and 10 itself
before its first power request (reset → protection → power, the order `spm_mtcmos_ctrl_conn()` uses
on its way down).

## The EMI window the firmware runs from

The vendor device tree asks for one region:

```
consys-reserve-memory { compatible = "mediatek,consys-reserve-memory"; no-map;
                        size = <0 0x400000>; alignment = <0 0x1000000>;
                        alloc-ranges = <0 0x40000000 0 0x80000000>; };
```

4 MiB, 16 MiB aligned, below 2 GiB. `wifi-reserve-memory` (3 MiB, `shared-dma-pool`) is a separate
WLAN DMA pool, not this window.

The kernel only uses the region through three AP-side registers, all in INFRACFG_AO
(`mt6785.dts` `reg[2]` = `0x10001000`, `INFRACFG_AO_BASE_INDEX = 2`), at offsets from
`platform/include/mt6785.h`:

| Register | Write | Meaning |
|---|---|---|
| `0x10001380` (`CONSYS_EMI_MAPPING_OFFSET 0x380`) | `(PA >> 16) & 0xfffff` | CONN's view of the AP EMI window |
| `0x10001388` (`CONSYS_EMI_PERI_MAPPING_OFFSET 0x388`) | `0x10003000 >> 16 = 0x1000` | INFRACFG_AO for the firmware |
| `0x1000139c` (`CONSYS_EMI_AP_MD_OFFSET 0x39c`) | MD shared-memory PA | only with the MD direct path (ECCCI); not needed for Wi-Fi |

The shift is 16 bits and the field is 20 bits, so any 64 KiB-aligned PA below 4 GiB is expressible;
the 16 MiB alignment is the vendor's allocation choice, not a limit of the register.
`platform/mt6785.c:consys_emi_set_remapping_reg()` writes the first two (and the third when
`CONFIG_MTK_ECCCI_DRIVER` supplies a modem buffer); `mtk_wmt_probe()` zeroes the whole region with
`memset_io()` before programming them.

The EMI MPU is a separate requirement: `consys_emi_mpu_set_region_protection()` protects region
**27** over `[PA, PA + size - 1]` with `NO_PROTECTION` for the AP-side domains and `FORBIDDEN` for
the rest (through `emi_mpu_set_protection()`, `CONFIG_MTK_EMI`). Without an MPU owner the radio's
accesses are not gated.

So XNU needs, before firmware: a 4 MiB (16 MiB aligned, to match the vendor) window inside its own
`0xc0000000–0xffcfffff`, zeroed, announced through `0x10001380`/`0x10001388`, plus the MPU region.
The loader knows the payload sizes and is the natural place to pick the address; it is not wired to
anything yet.

## Patch and firmware selection

`wmt_launcher` (lineage-23.0, 33,064 B, sha256 `e06038d7…`) reads the patch files from
`/vendor/firmware` (fallback `/system/etc/firmware`) and passes their metadata to the kernel through
`/dev/stpwmt` + `WMT_IOCTL_SET_ROM_PATCH_INFO`. The kernel's `struct wmt_rom_patch`
(`core/include/wmt_core.h`) is the shape of that metadata:

```
UINT8 ucDateTime[16]; UINT8 ucPLat[4]; UINT16 u2HwVer; UINT16 u2SwVer;
UINT32 u4PatchAddr; UINT32 u4PatchType; UINT32 u4CRC[4];     /* 48 bytes */
```

`mtk_wcn_soc_rom_patch_dwn()` walks the types (BT, Wi-Fi, …), asks for each patch's name and
address byte through `WMT_CTRL_GET_ROM_PATCH_INFO`, and writes it to `emi_ap_phy_addr + patch offset`
(the EMI addresses `CONSYS_EMI_AP_PHY_BASE 0x80068000` and `CONSYS_EMI_FW_PHY_BASE 0xf0068000` are
the CONN-side views, not AP addresses). XNU can bypass the ioctl path and parse the same header
files itself; the matching set is the one already verified for lineage-23.0
(`soc1_0_patch_mcu_2a_1_hdr.bin`, `soc1_0_ram_mcu_2a_1_hdr.bin`, `soc1_0_ram_wifi_2a_1_hdr.bin`,
`WIFI_RAM_CODE_soc1_0_2a_1.bin`, `WMT_SOC.cfg` with `co_clock_flag=1`).

## Still missing before a WLAN bring-up

- Power: VCN18 and VCN33_1/VCN33_2 rails, and XO/clock buffer (`co_clock_flag=1`).
- Pinmux, the CCIF4 path (`0x1024c000`), and the CONNSYS interrupt.
- An EMI MPU owner (region 27) and the actual patch/EMI copy test.
- Only after those: WLAN transport, association, and the Darwin side (Apple80211).

## Stage E2 status (2026-12-16, v6/v7)

v6 (`logs/wlan-1797394408/`) reached `INIT_CMD_ID_WIFI_START` (seq 7, 72 B) after three
DOWNLOAD_CONFIG acks (seq 1/4/6, status 0) and both EMI sections (`0x177000`/`0x771a0`,
`0x1fe000`/`0x23e90`), but `SW_SYNC0` stayed `0x4` (N9_DONE only) and the start ack was never read:
v6 drained RX rings only until the ack wait ended, then polled `SW_SYNC0` without touching the
rings; the deferred FUNC_CTRL event (`0 0x5`) was read ~2.4 s after `wifi start`.

v7 delta vs v6 and vs vendor (`fw_dl.c` `wlanDownloadFW`, `wlanConfigWifiFunc`/`Status`,
`cmm_asic_connac.c` `asicCapInit`/`asicEnableFWDownload`):

- wait for the FUNC_CTRL(WIFI,on) event `{02 06 01 00 status}` BEFORE the download (bounded, wall
  clock ~15 s, non-blocking BTIF LSR DR probe) instead of a fixed settle;
- write `CONN_HIF_ON_IRQ_ENA` BIT(0) (chip offset 0x7008 -> AP PA `0x18007008`) as `asicCapInit` does;
- `rx_drain` captures the matching CMD_RESULT for the wanted seq; one WIFI_START retry only if the
  ack is missing and ready bits are not full;
- unified post-start poll (~10 s wall): drains RX ring 1 and 0 every iteration, reads `SW_SYNC0`
  and `WCIR` (`0x18000000`, bit 21 WLAN_READY), early exit when `0x6` is set, time-series logs;
- `HAL_ENABLE_FWDL(FALSE)` clears `GLO_CFG` bit 9 (bypass_dmashdl_txring3) after the poll;
- EMI copy readback check (mismatch count) and `WCIR`/`glo_end`/`start_ack_status` in the summary.

Host suite `sh tools/mt6785-test/run.sh` passes (incl. the fake start-ack run with `sync0 0x6`).
v7 image: `output/rosemary-wlan7-1797422880/xnu-flashed-slot_a.img`, 39,340,032 B, sha256
`232b5fd6…6585de`, epoch `1797422880`. **Run on the phone 2026-12-16** (`logs/wlan7-1797422880/`):
FUNC_CTRL event pre-download OK, 3 DOWNLOAD_CONFIG acks seq 1/4/6 status 0, EMI copies mismatch 0,
`wifi start` seq 0xc, start ack `0xffffffff` (~2.37 s), retry seq 0xd also `0xffffffff`,
`SW_SYNC0` stayed `0x4` for 10 s, `WCIR 0x42424242` (wrong page).

## Stage E2 v8 (2026-12-18)

Delta vs v7, all from the vendor gen4m sources:

- register offsets corrected: `WPDMA_PAUSE_TX_Q` HIF+`0x0224`, `MCU2HOST_SW_INT_ENA` HIF+`0x01F4`
  (v7 wrote `0x4218`/`0x4220`), RX thresholds `0x0260`/`0x0264` written in `pdmaConfig(TRUE)` after
  the second `PAUSE_TX_Q=0`; diagnostics at `TOP_HCR 0x180b1008`, `STRAP_STA 0x180b1010`,
  `DBGCR01 0x18007104`, `WF_MAILBOX_DBG 0x1800711c`, `IRQ_STAT 0x18007004`, `MCU2HOST_SW_INT_STA
  0x180041f0`, `WPDMA_INT_STA 0x18004200` (cleared by write-back);
- `HAL_ENABLE_FWDL(TRUE)` sets GLO bit 9 after rings + dummy reg; `HAL_ENABLE_FWDL(FALSE)` clears
  it right after the download/start wait, before the ready poll;
- `wlanSetChipEcoInfo`: ACCESS_REG CID 3 query TOP_HVR `0x80021000`, wait EID 2 reply on RX ring 1
  (addr@+24, data@+28), then TOP_FVR `0x80021004` only if HVR succeeded;
- TX ring 0 (SW0->HW0) initialised with TXD `DMADONE=1`; TX ext registers use SW index;
- RX ring0 256x2352 (`CFG_RX_MAX_PKT_SIZE`), ring1 16x3840 (`RX_BUFFER_AGGRESIZE`), init order
  base/CIDX=size-1/CNT/ext; `rx_drain` follows `kalDevPortRead` (CIDX register read per pass,
  `halWpdmaGetRxDmaDoneCnt` formula, DMADONE poll, skip `LastSec0==0`/`SDLen0>buf`, restore
  SDPtr0/SDPtr1/SDLen0, publish CIDX);
- no WIFI_START retry; `SW_SYNC0` read before download logged as `ready_pre`.

v8 image: `output/rosemary-wlan8-1797557741/xnu-flashed-slot_a.img`, 39,340,032 B, sha256
`6fabaefd…a675`, epoch `1797557741`, kernel 14,915,448 B sha `4e213902…0e09`. Host suite passes.

### v8 run on the phone (2026-12-18)

`logs/wlan8-1797557741/` (`console-ramoops` 261,264 B sha `df11547d…fabda`, `pmsg-ramoops-0`
12,801 B sha `23032578…17962`). Stages A/D/E1 passed, `FUNC_CTRL(WIFI,on)` sent and event `0x5`
read before FWDL, HIF IRQ enabled, driver-own `0x30000`, DmaShdlInit, GLO
`0x10001870 -> 0x54001875` then bypass `0x54001a75`, all three TX rings and both RX rings
initialised, `ready_pre 0x2`, ACCESS_REG HVR/FVR both `0x8a00`, three DOWNLOAD_CONFIG acks
(seq 3/6/8, status 0), both EMI sections copied with readback mismatch 0,
`wifi start 0x48 0xe`, `start ack 0xe 0xffffffff` after ~2.4 s, `sync0 0x4`. The 700-iteration
post-start poll stayed `sync0 0x4`, `dbgcr 0xb04`, `irq 0x1`, `mailbox 0`, `int_sta 0x82`,
`int_msk 0x20080093`, TX HW ring 3 DIDX `0xe` (all 14 packets fetched), RX ring 1 DIDX `0x5`
only 5 events (EID 2 seq 1/2, EID 1 seq 3/6/8). No CMD_RESULT for seq 0xe; `SW_SYNC0` never
reached `0x6`.

## Stage E2 v9 (2026-12-18)

Only delta vs v8: `WIFI_START` payload `u4Override = 0x2` (`START_DELAY_CALIBRATION`, from
vendor `wlanConfigWifiFunc` where `fgIsSupportDelayCal` is true for non-6632 chips) and
`u4Address = 0` (`ram_entry = 0`, `PDA_N9`). Host fake asserts the 8 payload bytes and the
full suite passes. Kernel 14,915,456 B sha `2bb35557…f161`. Image
`output/rosemary-wlan9-1797561713/xnu-flashed-slot_a.img`, 39,340,032 B, sha256
`ef2ccbcf…0198`, epoch `1797561713`, loader 47,408 B sha `3205032f…e8b5`, payload 24,963,120 B
sha `bf72227a…0b7d`, CFW2 count 5 (1,563,227 B). Flashed to `boot_a`, booted, returned to
Android A.

Run logs `logs/wlan9-1797561713/` (`console-ramoops` sha `afc0c215…0b50`, `pmsg-ramoops-0`
sha `b5dc4888…5db17f`): identical to v8. `wifi start 0x48 0xe` → `start ack 0xe 0xffffffff`
~2.4 s later; 700-iteration poll `sync0 0x4`; `DBGCR01` was `0xb04` for every sample except a
single `0x9ed8` sample ~7.6 s after start, then back to `0xb04`; same int/mailbox/TX/RX state;
TX ring 3 DIDX `0xe`, RX ring 1 only 5 events, no start CMD_RESULT. Vendor power-off and
restore completed cleanly. The console summary line in `hakios.mtk6785_connsys.c` truncates
after `rxev`; individual `say()` lines carry the values.

Phone end state: Android A healthy (`_a`, `sys.boot_completed=1`, KernelSU), `boot_a` still
holds the v9 image (first 39,340,032 B sha `ef2ccbcf…0198`); stock restore from
`backup/2026-12-06-current/boot_a.img` (`1ea6e71e…f60bb2ee`) is pending via hardware fastboot
(Power+Volume Down). BCB `misc` first 32 bytes are zero.
