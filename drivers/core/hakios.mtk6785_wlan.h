#ifndef _HAKIOS_MTK6785_WLAN_H_
#define _HAKIOS_MTK6785_WLAN_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Stage E2: FUNC_CTRL(WIFI,on) over STP full mode, then download
 * WIFI_RAM_CODE_soc1_0_2a_1.bin to the CONNAC ('soc1_0', MT6631) WLAN core.
 * Every register below is from the vendor MT6785 tree (gen4m):
 * include/nic/mt66xx_reg.h (PCIE_HIF_BASE 0x4000 -> AP 0x18004000),
 * include/nic/connac_reg.h (CONN_HIF_BASE 0x7000, WPDMA_PAUSE_TX_Q 0x0224,
 * MCU2HOST_SW_INT_ENA 0x01F4, WPDMA_INT_STA 0x0200), chips/connac/connac.c
 * (connac_bus_info, connac_bus2chip_cr_mapping), chips/common/fw_dl.c
 * (wlanDownloadSection, wlanImageSectionConfig, wlanDownloadEMISection,
 * wlanGetConnacFwInfo), common/wlan_lib.c (wlanAdapterStart,
 * wlanSetChipEcoInfo, wlanAccessRegister), chips/common/cmm_asic_connac.c
 * (asicPdmaConfig, asicCapInit, asicFillInitCmdTxd), os/linux/hif/common/
 * hal_pdma.c (halWpdmaInitTxRing/RxRing, halWpdmaAllocRing,
 * halWpdmaGetRxDmaDoneCnt), kal_pdma.c (kalDevPortRead/Write).
 *
 * This header is the pure-logic half: all MMIO goes through the PA IO table,
 * DMA buffers are handed in by the caller, so tools/mt6785-test/wlan_test.c
 * runs the whole sequence against a fake.
 */

#define MTK6785_WLAN_HIF_PHYS   0x18004000ULL /* PCIE_HIF_BASE 0x4000 */
#define MTK6785_WLAN_HIF_SYS_REV        0x0000u
#define MTK6785_WLAN_INT_STA            0x0200u /* WPDMA_INT_STA */
#define MTK6785_WLAN_INT_MSK            0x0204u /* WPDMA_INT_MSK */
#define MTK6785_WLAN_GLO_CFG            0x0208u /* WPDMA_GLO_CFG */
#define MTK6785_WLAN_RST_PTR            0x020Cu /* WPDMA_RST_PTR */
#define MTK6785_WLAN_PAUSE_TX_Q         0x0224u /* WPDMA_PAUSE_TX_Q (connac_reg.h) */
#define MTK6785_WLAN_MCU2HOST_SW_INT_STA 0x01F0u
#define MTK6785_WLAN_MCU2HOST_SW_INT_ENA 0x01F4u
#define MTK6785_WLAN_PAUSE_RX_Q_TH10    0x0260u
#define MTK6785_WLAN_PAUSE_RX_Q_TH32    0x0264u
#define MTK6785_WLAN_APSRC_ACK_LOCK     0x0160u
#define MTK6785_WLAN_DUMMY_CR           0x00A8u /* CONN_DUMMY_CR */
#define MTK6785_WLAN_HIF_RST            0x0100u /* CONN_HIF_RST */
#define MTK6785_WLAN_SLP_PROT           0x0154u /* PDMA_SLP_PROT */
#define MTK6785_WLAN_SLP_PROT_EN        (1u << 0)
#define MTK6785_WLAN_SLP_PROT_RDY       (1u << 16)
/* DMASHDL scheduler (connac_dmashdl.h PCIE_HIF_DMASHDL_BASE 0x6000 is a
 * CHIP-base offset -> absolute 0x18006000 = HIF page + 0x2000). */
#define MTK6785_WLAN_DMASHDL_BASE       0x2000u
#define MTK6785_WLAN_DMASHDL_REFILL     0x2010u /* REFILL_CONTROL */
#define MTK6785_WLAN_DMASHDL_PKT_MAX    0x201cu /* PACKET_MAX_SIZE */
#define MTK6785_WLAN_DMASHDL_GROUP0     0x2020u /* GROUP0_CTRL, stride 4 */
#define MTK6785_WLAN_DMASHDL_QMAP0      0x20d0u
#define MTK6785_WLAN_DMASHDL_STATUS     0x2100u /* STATUS_RD */
#define MTK6785_WLAN_DMASHDL_STATUS_GP0 0x2140u
/* CONN_HIF_ON (CONN_HIF_BASE 0x7000) is a CHIP-base offset -> AP 0x18007000
 * = HIF page + 0x3000. LPCTL: driver-own handshake per mt66xx_reg.h
 * PCIE_LPCR_HOST_SET_OWN BIT(0) / CLR_OWN BIT(1). */
#define MTK6785_WLAN_LPCTL              0x3000u
#define MTK6785_WLAN_IRQ_STAT           0x3004u /* CONN_HIF_ON_IRQ_STAT */
#define MTK6785_WLAN_IRQ_ENA            0x3008u /* CONN_HIF_ON_IRQ_ENA */
#define MTK6785_WLAN_DBGCR01            0x3104u /* CONN_HIF_ON_DBGCR01 */
#define MTK6785_WLAN_WF_MAILBOX_DBG     0x311Cu /* CONN_HIF_BASE + 0x11C */
#define MTK6785_WLAN_LP_OWN_SET_BIT     (1u << 0)
#define MTK6785_WLAN_LP_OWN_CLR         (1u << 1)
#define MTK6785_WLAN_DMASHDL_PKTMAX_PLE 1u
#define MTK6785_WLAN_DMASHDL_PKTMAX_PSE (0x18u << 16) /* 0x18 * 128 = 3K */
#define MTK6785_WLAN_DMASHDL_GROUP0_VAL (3u | (0xfffu << 16))
#define MTK6785_WLAN_DMASHDL_REFILL_VAL 0xffff0000u /* groups 1-15 disabled */
#define MTK6785_WLAN_TX_RING0_CTRL      0x0300u /* CTRL0..3 stride 0x10 per HW ring */
#define MTK6785_WLAN_RX_RING0_CTRL      0x0400u
#define MTK6785_WLAN_TX_RING_EXT        0x0500u /* + SW ring * 4 */
#define MTK6785_WLAN_RX_RING_EXT        0x0580u /* + SW ring * 4 */

/* CONNAC_SW_SYNC0 (connac_reg.h): chip CR 0x81021140 -> AP PA 0x180C1140.
 * Ready = bits 1..2 (DRV_FM_STAT_SYNC shift 1, WIFI_FUNC_NO_CR4_READY_BITS
 * BITS(0,1) << 1). */
#define MTK6785_WLAN_SYNC0_PHYS 0x180c1140ULL
#define MTK6785_WLAN_SYNC0_READY_MASK 0x6u /* (0x3 << 1) */

/* CONN_TOP_MISC_OFF (chip 0x80020000 -> bus 0xB0000 -> AP 0x180B1000):
 * TOP_HVR/FVR/HCR/STRAP_STA. TOP_HVR/FVR are also what wlanSetChipEcoInfo
 * queries with INIT_CMD_ID_ACCESS_REG. */
#define MTK6785_WLAN_TOP_CFG_PHYS 0x180b1000ULL
#define MTK6785_WLAN_TOP_HVR      0x1000u
#define MTK6785_WLAN_TOP_FVR      0x1004u
#define MTK6785_WLAN_TOP_HCR      0x1008u
#define MTK6785_WLAN_STRAP_STA    0x1010u
#define MTK6785_WLAN_CHIP_TOP_HVR 0x80021000u
#define MTK6785_WLAN_CHIP_TOP_FVR 0x80021004u

/* BTIF LSR (wmt.c BTIF_PHYS 0x1100c000 + 0x14, LSR_DR bit 0). */
#define MTK6785_WLAN_BTIF_LSR_PHYS 0x1100c014ULL
#define MTK6785_WLAN_BTIF_LSR_DR   (1u << 0)

/* GLO_CFG field_conn bits (mt66xx_reg.h union). */
#define MTK6785_WLAN_GLO_TX_DMA_BUSY (1u << 1)
#define MTK6785_WLAN_GLO_RX_DMA_BUSY (1u << 3)
#define MTK6785_WLAN_GLO_TX_DMA_EN   (1u << 0)
#define MTK6785_WLAN_GLO_RX_DMA_EN   (1u << 2)
#define MTK6785_WLAN_GLO_BT_SIZE     (3u << 4)
#define MTK6785_WLAN_GLO_TX_WB_DDONE (1u << 6)
#define MTK6785_WLAN_GLO_BYPASS_RING3 (1u << 9)  /* bypass_dmashdl_txring3 */
#define MTK6785_WLAN_GLO_MULTI_DMA   (2u << 10)
#define MTK6785_WLAN_GLO_FIFO_LE     (1u << 12)
#define MTK6785_WLAN_GLO_ADDR_EXT    (1u << 26)  /* u4DmaMask 36 > 32 */
#define MTK6785_WLAN_GLO_CLK_GATE_DIS (1u << 30)

/* INT_MSK field_conn bits (mt66xx_reg.h union). */
#define MTK6785_WLAN_INT_RX_DONE_0   (1u << 0)
#define MTK6785_WLAN_INT_RX_DONE_1   (1u << 1)
#define MTK6785_WLAN_INT_TX_DONE     ((1u << 3) | (1u << 15) | (1u << 0))
#define MTK6785_WLAN_INT_SW_ENA      (1u << 29)

#define MTK6785_WLAN_ERROR_DETECT_MASK 0x3cu /* connac_reg.h:233 */

#define MTK6785_WLAN_RING_SIZE   256u /* TX ring size */
#define MTK6785_WLAN_RX0_SIZE    256u /* RX_RING0_SIZE */
#define MTK6785_WLAN_RX1_SIZE    16u  /* RX_RING1_SIZE */
#define MTK6785_WLAN_CMD_PKT     2048u /* CMD_PKT_SIZE_FOR_IMAGE */
#define MTK6785_WLAN_HW_RING_DATA0 0u  /* SW 0 */
#define MTK6785_WLAN_HW_RING_FWDL 3u   /* SW 4 (TX_RING_FWDL_IDX_4) */
#define MTK6785_WLAN_HW_RING_CMD  15u  /* SW 3 (TX_RING_CMD_IDX_3) */
#define MTK6785_WLAN_PKT_SIZE    (2048u + 64u)
#define MTK6785_WLAN_PKT_COUNT   4u
#define MTK6785_WLAN_RX0_BUF     2352u /* CFG_RX_MAX_PKT_SIZE */
#define MTK6785_WLAN_RX1_BUF     3840u /* RX_BUFFER_AGGRESIZE */
#define MTK6785_WLAN_RX_PKT_SIZE MTK6785_WLAN_RX0_BUF /* legacy alias */
/* DMA layout: 5 descriptor pages (TX SW0/HW0, TX SW3/HW15, TX SW4/HW3,
 * RX ring0, RX ring1), 4 packet pages, RX ring0 256x2352, RX ring1 16x3840.
 * RX ring 1 is the FWDL status port (HIF_IMG_DL_STATUS_PORT_IDX=1). */
#define MTK6785_WLAN_RX_RING_COUNT 2u
#define MTK6785_WLAN_DMA_COUNT      5u
#define MTK6785_WLAN_DMA_TX_SW0     0u
#define MTK6785_WLAN_DMA_TX_SW3     1u /* HW ring 15 */
#define MTK6785_WLAN_DMA_TX_SW4     2u /* HW ring 3 */
#define MTK6785_WLAN_DMA_RX0        3u
#define MTK6785_WLAN_DMA_RX1        4u
#define MTK6785_WLAN_DMA_PKT_OFF    0x5000u
#define MTK6785_WLAN_DMA_RXPACKET_OFF 0x9000u /* ring 0 pool */
#define MTK6785_WLAN_DMA_RXPACKET1_OFF \
    (MTK6785_WLAN_DMA_RXPACKET_OFF + MTK6785_WLAN_RX0_SIZE * MTK6785_WLAN_RX0_BUF)
#define MTK6785_WLAN_DMA_SIZE    (MTK6785_WLAN_DMA_RXPACKET1_OFF + \
    MTK6785_WLAN_RX1_SIZE * MTK6785_WLAN_RX1_BUF)

#define MTK6785_WLAN_FEATURE_EMI 0x80u /* DOWNLOAD_CONFIG_EMI BIT(7) */

enum mtk6785_wlan_status {
	MTK6785_WLAN_OK,
	MTK6785_WLAN_PARSE,       /* firmware tailer table does not fit */
	MTK6785_WLAN_FUNC_CTRL,   /* FUNC_CTRL(WIFI,on) could not be sent */
	MTK6785_WLAN_CSR,         /* HIF_SYS_REV read back 0xffffffff (unmapped) */
	MTK6785_WLAN_RING_TIMEOUT,/* a TX ring DIDX never caught up with CIDX */
	MTK6785_WLAN_EMI,         /* an EMI section did not fit the 4 MiB window */
	MTK6785_WLAN_SYNC_TIMEOUT,/* SW_SYNC0 ready bits never asserted */
	MTK6785_WLAN_FUNC_EVENT,  /* deferred FUNC_CTRL event missing/not status 0 */
	MTK6785_WLAN_DMA,         /* no DMA buffers handed in */
	MTK6785_WLAN_CMD_FAIL,    /* an init command (ACCESS_REG/CFG/START) failed */
};

struct mtk6785_wlan_io {
	void *context;
	uint32_t (*read32)(void *context, uint64_t pa);
	void (*write32)(void *context, uint64_t pa, uint32_t value);
	void (*delay_us)(void *context, unsigned us);
	void (*log)(void *context, const char *what, uint32_t a, uint32_t b);
	/* STP full-mode transport (the exported WMT helpers behind trampolines). */
	int (*btif_send_full)(void *context, const uint8_t *cmd, uint32_t cmd_len);
	int (*btif_recv_full)(void *context, uint8_t *evt, uint32_t room, uint32_t *len);
	/* EMI section copy: offset inside the 4 MiB window (addr & 0xFFFFFF). */
	bool (*emi_write)(void *context, uint32_t offset, const uint8_t *data, uint32_t length);
	/* Physically contiguous DMA: 5 descriptor pages (TX SW0, TX SW3, TX SW4,
	 * RX ring0, RX ring1), 4 packet pages, per-RX-ring packet pools. */
	uint64_t dma_pa[MTK6785_WLAN_DMA_COUNT];
	void *dma_va[MTK6785_WLAN_DMA_COUNT];
	uint64_t pkt_pa[MTK6785_WLAN_PKT_COUNT];
	uint8_t *pkt_va[MTK6785_WLAN_PKT_COUNT];
	uint64_t rxpkt_pa[MTK6785_WLAN_RX_RING_COUNT];
	uint8_t *rxpkt_va[MTK6785_WLAN_RX_RING_COUNT];
	uint32_t emi_size;
};

struct mtk6785_wlan_section {
	uint32_t addr;
	uint32_t len;
	uint32_t feature;
	uint32_t data_off; /* cumulative offset inside the firmware file */
};

struct mtk6785_wlan_report {
	uint32_t sections;
	uint32_t chip_info;
	uint32_t eco;
	uint32_t csr_rev;
	uint32_t glo_before, glo_after, glo_end;
	uint32_t int_msk;
	uint32_t sync0;
	uint32_t top_hvr, top_fvr, top_hcr, strap;
	uint32_t ready_pre; /* SW_SYNC0 read by the pre-download READY_CHECK */
	uint32_t func_status; /* 0xffffffff = FUNC_CTRL event never read */
	uint32_t packets_sent;
	uint32_t failed_section;
	uint32_t ring_cidx, ring_didx;
	uint32_t rx_events;
	uint32_t cfg_ack_status; /* 0xffffffff = CMD_RESULT for DOWNLOAD_CONFIG never arrived */
	uint32_t start_ack_status; /* 0xffffffff = CMD_RESULT for WIFI_START never arrived */
	uint32_t last_evt_eid, last_evt_seq, last_evt_status;
	uint32_t int_sta;
	uint32_t dbgcr, mailbox, irq_stat, mcu2host_sta;
	uint32_t tx_didx0, tx_didx3, tx_didx15;
	uint32_t rx0_didx, rx1_didx;
};

uint32_t mtk6785_wlan_data_mode(uint32_t feature);

/* CONNAC tailer parse (fw_dl.c wlanGetConnacTailerInfo/wlanGetConnacFwInfo):
 * 36-byte common tailer at EOF, then regionnum 40-byte tailers before it,
 * each: crc@0, real@4, block@8, res@12, addr@16, len@20, feature@24, res2[15].
 * Data starts at file offset 0 and follows cumulatively by u4Len. */
bool mtk6785_wlan_parse(const uint8_t *file, uint32_t size,
    struct mtk6785_wlan_section *out, uint32_t max_sections,
    uint32_t *count, uint32_t *chip_info, uint32_t *eco);

/* Build one init-cmd packet: 32 B pending header + 32 B INIT_HIF_TX_HEADER
 * (incl. 28 B INIT_WIFI_CMD) + payload at offset 64. Returns total size. */
uint32_t mtk6785_wlan_build_packet(uint8_t *pkt, uint32_t pkt_room, uint8_t cid,
    uint8_t seq, const uint8_t *payload, uint32_t payload_len);

/*
 * The whole stage-E2 sequence in one run. FUNC_CTRL(WIFI,on) is sent first
 * and its event read before FWDL; then the AXI CSR probe, HIF irq enable,
 * driver-own, DmaShdlInit, pdmaConfig(false), all TX rings (HW 0/15/3) and
 * both RX rings (256x2352 / 16x3840), pdmaConfig(true), dummy reg,
 * HAL_ENABLE_FWDL(true), wlanSetChipEcoInfo (ACCESS_REG TOP_HVR/TOP_FVR),
 * pre-download READY_CHECK, per-section DOWNLOAD_CONFIG (CID 1) + 2048-byte
 * chunks (CID 0) on HW ring 3 or EMI memcpy, INIT_CMD_ID_WIFI_START (CID 2),
 * HAL_ENABLE_FWDL(false), SW_SYNC0 ready poll, diagnostics and the deferred
 * FUNC_CTRL event. On a section failure the sync poll and diagnostics still
 * run (bounded) so one boot shows everything.
 */
enum mtk6785_wlan_status mtk6785_wlan_run(const struct mtk6785_wlan_io *io,
    const uint8_t *file, uint32_t size, struct mtk6785_wlan_report *report);

#endif
