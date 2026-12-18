/*
 * Stage E2 pure logic: FUNC_CTRL(WIFI,on) + CONNAC 'soc1_0' WLAN firmware
 * download over the AXI WPDMA rings. All constants come from the vendor
 * sources named in hakios.mtk6785_wlan.h; nothing here touches memory
 * except through the IO table.
 */
#include "hakios.mtk6785_wlan.h"

#include <string.h>

/* XNU delay(100) sleeps ~1.5 ms of wall time on rosemary (runs 1-3: a
 * 20000-try wait burned ~31 s) but it does yield the CPU. Poll with a sleep
 * every iteration and a 1500-try bound (~2.3 s wall, vendor-scale) so the
 * touch worker is never starved by a busy loop (v4 busy-polling coincided
 * with sparse touch posts on the device). */
#define RING_TRIES   1500u
#define ACK_TRIES    1500u
#define POLL_US      100u
/* v7 wall budgets: delay_us(1000) sleeps ~14.7 ms of wall time on rosemary. */
#define FUNC_WAIT_TRIES  1024u /* ~15 s for the FUNC_CTRL event */
#define FUNC_LOG_EVERY   128u  /* ~1.9 s */
#define START_POLL_TRIES 700u  /* ~10 s after WIFI_START */
#define START_LOG_EVERY  32u   /* ~0.5 s */
#define DMA_DONE_TRIES   1000u /* kalWaitRxDmaDone, bounded (vendor 100k x 10us) */
#define DMA_DONE_US      10u

static void
say(const struct mtk6785_wlan_io *io, const char *what, uint32_t a, uint32_t b)
{
	if (io->log) {
		io->log(io->context, what, a, b);
	}
}

static enum mtk6785_wlan_status ring_send(const struct mtk6785_wlan_io *io,
    uint32_t hw_ring, uint32_t pkt_len, uint32_t pkt_slot,
    struct mtk6785_wlan_report *rep);

static uint32_t
ld32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
st16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void
st32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* fw_dl.c wlanGetDataMode(): feature -> DOWNLOAD_CONFIG data mode.
 * CFG_ENABLE_FW_DOWNLOAD_ACK=1 (config.h) sets BIT(31) unconditionally. */
uint32_t
mtk6785_wlan_data_mode(uint32_t feature)
{
	uint32_t mode = 1u << 31; /* DOWNLOAD_CONFIG_ACK_OPTION */

	if (feature & 0x01u) { /* FW_FEATURE_SET_ENCRY */
		mode |= (1u << 3); /* DOWNLOAD_CONFIG_RESET_OPTION */
		mode |= (feature & 0x06u); /* key index BITS(1,2) */
		mode |= 0x01u; /* DOWNLOAD_CONFIG_ENCRYPTION_MODE */
	}
	if (feature & 0x10u) { /* FW_FEATURE_ENCRY_MODE (scramble) */
		mode |= (1u << 6); /* DOWNLOAD_CONFIG_ENCRY_MODE_SEL */
	}
	return mode;
}

bool
mtk6785_wlan_parse(const uint8_t *file, uint32_t size,
    struct mtk6785_wlan_section *out, uint32_t max_sections,
    uint32_t *count, uint32_t *chip_info, uint32_t *eco)
{
	if (!file || size < 36) {
		return false;
	}
	const uint8_t *common = file + size - 36;

	/* TAILER_COMMON_FORMAT_T: ucChipInfo@0, ucEcoCode@1, ucRegionNum@2,
	 * ucFormatVer@3, ucFormatFlag@4, reserved[2], ramver[10], date[15], crc.
	 * The phone file: chip 7, eco 0, regions 5, fmtver 2, fmtflag 1. */
	uint32_t regionnum = common[2];

	if (chip_info) {
		*chip_info = common[0];
	}
	if (eco) {
		*eco = common[1];
	}
	if (regionnum == 0 || regionnum > 10 || regionnum > max_sections ||
	    size < 36 + regionnum * 40) {
		return false;
	}
	uint32_t tailer_base = size - 36 - regionnum * 40;
	uint32_t data_off = 0;

	for (uint32_t i = 0; i < regionnum; i++) {
		const uint8_t *t = file + tailer_base + i * 40;

		out[i].addr = ld32(t + 16);
		out[i].len = ld32(t + 20);
		out[i].feature = t[24];
		out[i].data_off = data_off;
		if (out[i].len > size || data_off > size - out[i].len) {
			return false;
		}
		data_off += out[i].len;
	}
	/* Data must end at or before the tailers (a release-info blob may sit
	 * between the last section and the tailer base on this file). */
	if (data_off > tailer_base) {
		return false;
	}
	*count = regionnum;
	return true;
}

uint32_t
mtk6785_wlan_build_packet(uint8_t *pkt, uint32_t pkt_room, uint8_t cid,
    uint8_t seq, const uint8_t *payload, uint32_t payload_len)
{
	uint32_t total = 64 + payload_len;

	if (!pkt || pkt_room < total) {
		return 0;
	}
	memset(pkt, 0, total);
	/* Pending-for-HW header (32 B). */
	st16(pkt + 0, (uint16_t)total); /* u2TxByteCount = info len incl. both headers */
	st16(pkt + 2, cid == 0 ? 0xf800u : 0x8000u); /* PDA PQ_ID / CMD PQ_ID */
	pkt[5] = 0xa0; /* ucHeaderFormat */
	pkt[7] = cid == 0 ? 0x03u : 0x02u; /* ucPktFt: PDA_FWDL / CMD (ucOwnMAC 0) */
	/* INIT_HIF_TX_HEADER (32 B) at offset 32. asicFillInitCmdTxdInfo
	 * never writes u2PQ_ID@34 (the buffer is zeroed), so it stays 0
	 * here too; runs 1-3 sent 0x8000 and the MCU never acked. */
	st16(pkt + 32, (uint16_t)(total - 32)); /* u2TxByteCount */
	pkt[36] = cid; /* INIT_WIFI_CMD.ucCID */
	pkt[37] = 0xa0; /* ucPktTypeID */
	pkt[39] = seq; /* ucSeqNum */
	if (payload_len) {
		memcpy(pkt + 64, payload, payload_len);
	}
	return total;
}


/* The rings and packets are DMA memory the CPU reaches through cached
 * mappings; clean before handing them to the WPDMA and invalidate before
 * reading back what it wrote (RX descriptors/packets). No-ops on the host. */
static void
dma_clean(const void *ptr, uint32_t len)
{
#if defined(__aarch64__)
	uintptr_t a = (uintptr_t)ptr & ~(uintptr_t)63;
	uintptr_t end = (uintptr_t)ptr + len;

	for (; a < end; a += 64) {
		__asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)ptr;
	(void)len;
#endif
}

static void
dma_inval(const void *ptr, uint32_t len)
{
#if defined(__aarch64__)
	uintptr_t a = (uintptr_t)ptr & ~(uintptr_t)63;
	uintptr_t end = (uintptr_t)ptr + len;

	for (; a < end; a += 64) {
		__asm__ volatile("dc ivac, %0" ::"r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)ptr;
	(void)len;
#endif
}

static uint64_t
rx_ctrl_pa(uint32_t hw_ring, uint32_t word)
{
	return MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_RX_RING0_CTRL + hw_ring * 0x10 + word * 4;
}

static uint64_t
tx_ctrl_pa(uint32_t hw_ring, uint32_t word)
{
	return MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_TX_RING0_CTRL + hw_ring * 0x10 + word * 4;
}

/* Log SW_SYNC0 and TOP_HCR together at each milestone (v7 diagnostics; WCIR
 * at 0x18000000 read 0x42424242, that page is not the MCR WCIR). */
static void
snap_sync(const struct mtk6785_wlan_io *io, const char *what)
{
	uint32_t sync0 = io->read32(io->context, MTK6785_WLAN_SYNC0_PHYS);
	uint32_t hcr = io->read32(io->context, MTK6785_WLAN_TOP_CFG_PHYS + MTK6785_WLAN_TOP_HCR);

	say(io, what, sync0, hcr);
}

static uint32_t
tx_dma_idx(uint32_t hw_ring)
{
	switch (hw_ring) {
	case MTK6785_WLAN_HW_RING_DATA0: return MTK6785_WLAN_DMA_TX_SW0;
	case MTK6785_WLAN_HW_RING_CMD: return MTK6785_WLAN_DMA_TX_SW3;
	case MTK6785_WLAN_HW_RING_FWDL: return MTK6785_WLAN_DMA_TX_SW4;
	}
	return MTK6785_WLAN_DMA_TX_SW4;
}

static uint32_t
rx_ring_size(uint32_t ring)
{
	return ring == 0 ? MTK6785_WLAN_RX0_SIZE : MTK6785_WLAN_RX1_SIZE;
}

static uint32_t
rx_ring_buf(uint32_t ring)
{
	return ring == 0 ? MTK6785_WLAN_RX0_BUF : MTK6785_WLAN_RX1_BUF;
}

/* halWpdmaAllocTxRing: every TXD cell starts with DMADONE=1, all else 0. */
static void
tx_desc_init(const struct mtk6785_wlan_io *io, uint32_t hw_ring)
{
	uint32_t *desc = (uint32_t *)io->dma_va[tx_dma_idx(hw_ring)];

	for (uint32_t i = 0; i < MTK6785_WLAN_RING_SIZE; i++) {
		desc[i * 4 + 0] = 0;
		desc[i * 4 + 1] = 1u << 31; /* DMADONE */
		desc[i * 4 + 2] = 0;
		desc[i * 4 + 3] = 0;
	}
	dma_clean(desc, MTK6785_WLAN_RING_SIZE * 16);
}

/* halWpdmaAllocRxRing: every descriptor points at its own packet
 * buffer (SDPtr0, SDPtr1 = PA>>32, SDLen0 = buffer size, DMADONE = 0). */
static void
rx_desc_init(const struct mtk6785_wlan_io *io, uint32_t ring)
{
	uint32_t *desc = (uint32_t *)io->dma_va[MTK6785_WLAN_DMA_RX0 + ring];
	uint32_t size = rx_ring_size(ring);
	uint32_t buf = rx_ring_buf(ring);

	for (uint32_t i = 0; i < size; i++) {
		uint64_t pa = io->rxpkt_pa[ring] + (uint64_t)i * buf;

		desc[i * 4 + 0] = (uint32_t)pa;
		desc[i * 4 + 1] = buf << 16; /* SDLen0, DMADONE=0 */
		desc[i * 4 + 2] = (uint32_t)((pa >> 32) & 0xfu); /* SDPtr1 ext */
		desc[i * 4 + 3] = 0;
	}
	dma_clean(desc, size * 16);
}

/* halWpdmaGetRxDmaDoneCnt: DIDX is the next free index; RxCpuIdx is the
 * CIDX register value (not incremented). */
static uint32_t
rx_done_cnt(uint32_t max, uint32_t cidx, uint32_t didx)
{
	max &= 0x0fffu;
	if (max == 0 || max > MTK6785_WLAN_RING_SIZE) {
		return 0;
	}
	if (cidx > didx) {
		return max + didx - cidx - 1;
	}
	if (cidx < didx) {
		return didx - cidx - 1;
	}
	return max - 1;
}

struct rx_expect {
	uint8_t cmd_seq;      /* EID 1 CMD_RESULT seq wanted (0 = none) */
	uint32_t *cmd_ack;    /* 0xffffffff until the result arrives */
	uint8_t reg_seq;      /* EID 2 ACCESS_REG seq wanted (0 = none) */
	bool *reg_done;
	uint32_t *reg_addr_got;
	uint32_t *reg_data_got;
};

/* kalDevPortRead semantics: read CIDX each pass, check the DIDX formula,
 * poll the descriptor DMADONE bit, skip segmented/oversized packets, parse
 * the INIT_WIFI_EVENT at packet+16 (CONNAC_INIT_EVT_RX_DESC_LENGTH), then
 * restore SDPtr0/SDPtr1/SDLen0, clear DMADONE and publish the new CIDX.
 * Returns true when at least one non-skipped event was parsed. */
static bool
rx_drain(const struct mtk6785_wlan_io *io, uint32_t ring, bool *seg,
    struct mtk6785_wlan_report *rep, const struct rx_expect *exp)
{
	uint32_t size = rx_ring_size(ring);
	uint32_t buf = rx_ring_buf(ring);
	uint8_t *ring_va = (uint8_t *)io->dma_va[MTK6785_WLAN_DMA_RX0 + ring];
	bool parsed = false;

	for (uint32_t n = 0; n < size; n++) {
		uint32_t cidx = io->read32(io->context, rx_ctrl_pa(ring, 2));
		uint32_t didx = io->read32(io->context, rx_ctrl_pa(ring, 3));
		uint32_t cpu;
		uint32_t *desc;
		uint8_t *pkt;
		uint32_t w1, sdl0, last0;
		bool skip = false;

		cidx %= size;
		if (rx_done_cnt(size, cidx, didx % size) == 0) {
			break;
		}
		cpu = (cidx + 1) % size;
		desc = (uint32_t *)(ring_va + cpu * 16);
		pkt = io->rxpkt_va[ring] + (size_t)cpu * buf;
		dma_inval(desc, 16);
		for (uint32_t t = 0; (desc[1] & (1u << 31)) == 0; t++) {
			if (t >= DMA_DONE_TRIES) {
				say(io, "wlan: rx dma done timeout", ring, cpu);
				return parsed;
			}
			io->delay_us(io->context, DMA_DONE_US);
		}
		w1 = desc[1];
		sdl0 = (w1 >> 16) & 0x3fffu;
		last0 = (w1 >> 30) & 1u;
		if (!last0 || *seg) {
			/* Rx segmented packet (kalDevPortRead skip path). */
			if (last0) {
				*seg = false;
			} else {
				*seg = true;
			}
			skip = true;
		} else if (sdl0 > buf) {
			skip = true;
		}
		if (!skip) {
			uint32_t eid, seq, status;
			uint64_t cell_pa = io->rxpkt_pa[ring] + (uint64_t)cpu * buf;

			dma_inval(pkt, 64);
			eid = pkt[16 + 4];
			seq = pkt[16 + 5];
			status = pkt[16 + 8];
			rep->rx_events++;
			rep->last_evt_eid = eid;
			rep->last_evt_seq = seq;
			rep->last_evt_status = status;
			if (exp && eid == 1 && exp->cmd_seq != 0 && seq == exp->cmd_seq &&
			    exp->cmd_ack) {
				*exp->cmd_ack = status;
			}
			if (exp && eid == 2 && exp->reg_seq != 0 && seq == exp->reg_seq &&
			    exp->reg_done && !*exp->reg_done) {
				if (exp->reg_addr_got) {
					*exp->reg_addr_got = ld32(pkt + 24);
				}
				if (exp->reg_data_got) {
					*exp->reg_data_got = ld32(pkt + 28);
				}
				*exp->reg_done = true;
			}
			say(io, "wlan: rx evt", (eid << 8) | seq, status);
			/* Restore the descriptor for reuse. */
			desc[0] = (uint32_t)cell_pa;
			desc[2] = (uint32_t)((cell_pa >> 32) & 0xfu);
			parsed = true;
		}
		desc[1] = buf << 16; /* SDLen0, LastSec0=0, DMADONE=0 */
		desc[3] = 0;
		dma_clean(desc, 16);
		io->write32(io->context, rx_ctrl_pa(ring, 2), cpu); /* CIDX release */
	}
	return parsed;
}

/* CFG_ENABLE_FW_DOWNLOAD_ACK: after DOWNLOAD_CONFIG (and WIFI_START) the
 * vendor waits for INIT_EVENT_ID_CMD_RESULT with the command's seqnum
 * (fw_dl.c wlanConfigWifiFuncStatus), on the FWDL status port = RX ring 1.
 * Ring 0 is drained too so its events are logged, not silently dropped. */
static uint32_t
rx_wait_cmd_result(const struct mtk6785_wlan_io *io, bool *seg,
    struct mtk6785_wlan_report *rep, uint8_t want_seq)
{
	uint32_t ack = 0xffffffffu;
	struct rx_expect exp = { 0 };

	exp.cmd_seq = want_seq;
	exp.cmd_ack = &ack;
	for (uint32_t tr = 0; tr < ACK_TRIES && ack == 0xffffffffu; tr++) {
		rx_drain(io, 1, &seg[1], rep, &exp);
		rx_drain(io, 0, &seg[0], rep, NULL);
		if (ack != 0xffffffffu) {
			break;
		}
		io->delay_us(io->context, POLL_US); /* yields: see RING_TRIES note */
	}
	return ack;
}

static void
access_reg_send(const struct mtk6785_wlan_io *io, uint8_t cseq, uint32_t addr,
    uint32_t *slot_out, uint32_t *total_out)
{
	uint8_t payload[12];
	uint32_t slot = *slot_out;

	memset(payload, 0, sizeof(payload));
	payload[0] = 0; /* query */
	st32(payload + 4, addr);
	st32(payload + 8, 0);
	*total_out = mtk6785_wlan_build_packet(io->pkt_va[slot], MTK6785_WLAN_PKT_SIZE,
	    3, cseq, payload, sizeof(payload));
}

/* wlanSetChipEcoInfo: ACCESS_REG query TOP_HVR, wait for the EID 2 reply,
 * then (only if HVR succeeded, vendor else-if) query TOP_FVR. Reply carries
 * the address at packet+24 and data at packet+28 on RX ring 1. */
static bool
chip_eco_info(const struct mtk6785_wlan_io *io, bool *seg, uint8_t *seq,
    struct mtk6785_wlan_report *rep)
{
	uint32_t hvr_slot = 0, fvr_slot = 1;
	uint32_t total;
	uint8_t hvr_seq = ++(*seq);
	bool done_h = false, done_f = false;
	uint32_t h_addr = 0xffffffffu, h_data = 0;
	uint32_t f_addr = 0xffffffffu, f_data = 0;
	struct rx_expect exp = { 0 };

	access_reg_send(io, hvr_seq, MTK6785_WLAN_CHIP_TOP_HVR, &hvr_slot, &total);
	say(io, "wlan: access reg query", MTK6785_WLAN_CHIP_TOP_HVR, hvr_seq);
	if (!total || ring_send(io, MTK6785_WLAN_HW_RING_FWDL, total, hvr_slot, rep) !=
	    MTK6785_WLAN_OK) {
		return false;
	}
	exp.reg_seq = hvr_seq;
	exp.reg_done = &done_h;
	exp.reg_addr_got = &h_addr;
	exp.reg_data_got = &h_data;
	for (uint32_t tr = 0; tr < ACK_TRIES && !done_h; tr++) {
		rx_drain(io, 1, &seg[1], rep, &exp);
		rx_drain(io, 0, &seg[0], rep, NULL);
		if (done_h) {
			break;
		}
		io->delay_us(io->context, POLL_US);
	}
	say(io, "wlan: access reg reply", h_addr, h_data);
	if (!done_h || h_addr != MTK6785_WLAN_CHIP_TOP_HVR) {
		return false;
	}
	rep->top_hvr = h_data;
	/* Vendor: only query FVR when HVR succeeded (else-if). */
	{
		uint8_t fvr_seq = ++(*seq);

		access_reg_send(io, fvr_seq, MTK6785_WLAN_CHIP_TOP_FVR, &fvr_slot, &total);
		say(io, "wlan: access reg query", MTK6785_WLAN_CHIP_TOP_FVR, fvr_seq);
		if (!total || ring_send(io, MTK6785_WLAN_HW_RING_FWDL, total, fvr_slot, rep) !=
		    MTK6785_WLAN_OK) {
			return false;
		}
		exp.reg_seq = fvr_seq;
		exp.reg_done = &done_f;
		exp.reg_addr_got = &f_addr;
		exp.reg_data_got = &f_data;
		for (uint32_t tr = 0; tr < ACK_TRIES && !done_f; tr++) {
			rx_drain(io, 1, &seg[1], rep, &exp);
			rx_drain(io, 0, &seg[0], rep, NULL);
			if (done_f) {
				break;
			}
			io->delay_us(io->context, POLL_US);
		}
		say(io, "wlan: access reg reply", f_addr, f_data);
		if (!done_f || f_addr != MTK6785_WLAN_CHIP_TOP_FVR) {
			return false;
		}
		rep->top_fvr = f_data;
	}
	return true;
}

static void
ring_init_tx(const struct mtk6785_wlan_io *io, uint32_t hw_ring, uint32_t sw_ring)
{
	uint64_t pa = io->dma_pa[tx_dma_idx(hw_ring)];

	/* halWpdmaInitTxRing: base low, CIDX=0, CNT, then the ext word
	 * (asicPdmaTxRingExtCtrl uses the SW ring index). */
	io->write32(io->context, tx_ctrl_pa(hw_ring, 0), (uint32_t)pa);
	io->write32(io->context, tx_ctrl_pa(hw_ring, 2), 0); /* CIDX */
	io->write32(io->context, tx_ctrl_pa(hw_ring, 1), MTK6785_WLAN_RING_SIZE); /* CNT */
	say(io, "wlan: tx ring ctrl0 (base)", (uint32_t)pa, hw_ring);
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_TX_RING_EXT + sw_ring * 4,
	    (uint32_t)((pa >> 32) & 0xfu));
}

static void
ring_init_rx(const struct mtk6785_wlan_io *io, uint32_t ring, uint32_t sw_ring)
{
	uint64_t pa = io->dma_pa[MTK6785_WLAN_DMA_RX0 + ring];
	uint32_t size = rx_ring_size(ring);
	uint64_t base = MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_RX_RING0_CTRL + ring * 0x10;

	/* halWpdmaInitRxRing: base, CIDX = RingSize-1 (empty), CNT, ext. */
	io->write32(io->context, base + 0, (uint32_t)pa);
	io->write32(io->context, base + 8, size - 1);
	io->write32(io->context, base + 4, size);
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_RX_RING_EXT + sw_ring * 4,
	    (uint32_t)((pa >> 32) & 0xfu));
}

/* kalDevPortWrite / halWpdmaWriteCmd for one packet already built in
 * pkt_va: fill the TXD at CIDX, publish it, then poll DIDX (bounded). */
static enum mtk6785_wlan_status
ring_send(const struct mtk6785_wlan_io *io, uint32_t hw_ring, uint32_t pkt_len,
    uint32_t pkt_slot, struct mtk6785_wlan_report *rep)
{
	void *ring_va = io->dma_va[tx_dma_idx(hw_ring)];
	uint32_t cidx = io->read32(io->context, tx_ctrl_pa(hw_ring, 2)) % MTK6785_WLAN_RING_SIZE;
	uint32_t *txd = (uint32_t *)((uint8_t *)ring_va + cidx * 16);
	uint32_t ncidx = (cidx + 1) % MTK6785_WLAN_RING_SIZE;

	txd[0] = (uint32_t)io->pkt_pa[pkt_slot]; /* SDPtr0 */
	txd[1] = (pkt_len << 16) | (1u << 30); /* SDLen0 | LastSec0, DMADone=0, SDLen1=0 */
	txd[2] = 0; /* SDPtr1 */
	txd[3] = (uint32_t)((io->pkt_pa[pkt_slot] >> 32) & 0xfu); /* SDPtr0Ext | SDPtr1Ext<<16 */
	dma_clean(io->pkt_va[pkt_slot], pkt_len);
	dma_clean(txd, 16);
	io->write32(io->context, tx_ctrl_pa(hw_ring, 2), ncidx); /* CIDX publish */
	rep->packets_sent++;
	rep->ring_cidx = ncidx;
	for (uint32_t t = 0; t < RING_TRIES; t++) {
		uint32_t didx = io->read32(io->context, tx_ctrl_pa(hw_ring, 3)) % MTK6785_WLAN_RING_SIZE;

		rep->ring_didx = didx;
		if (didx == ncidx) {
			return MTK6785_WLAN_OK;
		}
		io->delay_us(io->context, POLL_US); /* yields: see RING_TRIES note */
	}
	dma_inval(txd, 16);
	rep->int_sta = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_INT_STA);
	say(io, "wlan: ring didx stuck", rep->ring_didx, ncidx);
	say(io, "wlan: stuck int_sta/glo", rep->int_sta,
	    io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_GLO_CFG));
	say(io, "wlan: stuck txd w0/w1", txd[0], txd[1]);
	say(io, "wlan: stuck txd w2/w3", txd[2], txd[3]);
	return MTK6785_WLAN_RING_TIMEOUT;
}

static void
int_mask_set(const struct mtk6785_wlan_io *io, bool enable)
{
	uint64_t pa = MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_INT_MSK;
	uint32_t v = io->read32(io->context, pa);

	if (enable) {
		v |= MTK6785_WLAN_INT_RX_DONE_0 | MTK6785_WLAN_INT_RX_DONE_1 |
		    (MTK6785_WLAN_INT_TX_DONE << 4) | MTK6785_WLAN_INT_SW_ENA;
		v &= ~((1u << 20) | (1u << 21) | (1u << 22) | (1u << 23)); /* coherent/dly */
	} else {
		v &= ~(MTK6785_WLAN_INT_RX_DONE_0 | MTK6785_WLAN_INT_RX_DONE_1 |
		    (0xffffu << 4) | MTK6785_WLAN_INT_SW_ENA);
	}
	io->write32(io->context, pa, v);
}

/* halSetDriverOwn via asicLowPowerOwnClear/Read: write CLR_OWN to LPCTL,
 * then poll until the SET_OWN bit reads 0. Bounded, diagnostic. */
static void
driver_own(const struct mtk6785_wlan_io *io)
{
	uint64_t lpctl = MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_LPCTL;
	uint32_t v = io->read32(io->context, lpctl);
	bool owned = false;

	say(io, "wlan: lpctl before", v, 0);
	io->write32(io->context, lpctl, MTK6785_WLAN_LP_OWN_CLR);
	for (uint32_t t = 0; t < RING_TRIES; t++) {
		v = io->read32(io->context, lpctl);
		if ((v & MTK6785_WLAN_LP_OWN_SET_BIT) == 0) {
			owned = true;
			break;
		}
		io->delay_us(io->context, POLL_US);
	}
	say(io, "wlan: driver own", owned ? 1u : 0u, v);
}

/* asicPcieDmaShdlInit (cmm_asic_connac.c) for connac_bus_info: with
 * tx_ring0_data_idx == tx_ring1_data_idx (both 0) and tx_ring2_data_idx
 * 0, group1 refill stays disabled, GROUP1/2_CTRL are written 0 and
 * Q_MAP0 stays 0, exactly as the vendor computes for this chip.
 * halHifSwInfoInit calls it before halWpdmaInitRing. */
static void
dmashdl_init(const struct mtk6785_wlan_io *io)
{
	uint64_t base = MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DMASHDL_BASE;
	uint32_t v = io->read32(io->context, base + 0x1cu);

	v &= ~(0xfffu | (0xfffu << 16)); /* PLE/PSE pkt max size masks */
	v |= MTK6785_WLAN_DMASHDL_PKTMAX_PLE | MTK6785_WLAN_DMASHDL_PKTMAX_PSE;
	io->write32(io->context, base + 0x1cu, v);
	io->write32(io->context, base + 0x10u, MTK6785_WLAN_DMASHDL_REFILL_VAL);
	io->write32(io->context, base + 0x20u, MTK6785_WLAN_DMASHDL_GROUP0_VAL);
	for (uint32_t g = 1; g < 16u; g++) {
		io->write32(io->context, base + 0x20u + g * 4, 0);
	}
	io->write32(io->context, base + 0xd0u, 0); /* Q_MAP0 */
	say(io, "wlan: dmashdl init", v,
	    io->read32(io->context, base + 0x100u));
}

/* asicPdmaConfig(FALSE/TRUE) (cmm_asic_connac.c). The bypass bit is NOT
 * touched here: HAL_ENABLE_FWDL(TRUE) is a separate call after the rings
 * and dummy reg, HAL_ENABLE_FWDL(FALSE) after the download returns. */
static void
pdma_config(const struct mtk6785_wlan_io *io, bool enable)
{
	uint64_t glo = MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_GLO_CFG;
	uint32_t v = io->read32(io->context, glo);

	int_mask_set(io, enable);
	if (enable) {
		v |= MTK6785_WLAN_GLO_TX_DMA_EN | MTK6785_WLAN_GLO_RX_DMA_EN |
		    MTK6785_WLAN_GLO_BT_SIZE | MTK6785_WLAN_GLO_TX_WB_DDONE |
		    MTK6785_WLAN_GLO_ADDR_EXT | MTK6785_WLAN_GLO_MULTI_DMA |
		    MTK6785_WLAN_GLO_FIFO_LE | MTK6785_WLAN_GLO_CLK_GATE_DIS;
	} else {
		v &= ~(MTK6785_WLAN_GLO_TX_DMA_EN | MTK6785_WLAN_GLO_RX_DMA_EN);
	}
	io->write32(io->context, glo, v);
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_PAUSE_TX_Q, 0);
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_MCU2HOST_SW_INT_ENA,
	    MTK6785_WLAN_ERROR_DETECT_MASK);
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_APSRC_ACK_LOCK,
	    io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_APSRC_ACK_LOCK) | (1u << 4));
	say(io, enable ? "wlan: glo cfg on" : "wlan: glo cfg off", v, 0);
	if (enable) {
		/* configPdmaRxRingThreshold: TH0/1 = 2, TH2/3 = 2. */
		io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_PAUSE_TX_Q, 0);
		io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_PAUSE_RX_Q_TH10,
		    2u | (2u << 16));
		io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_PAUSE_RX_Q_TH32,
		    2u | (2u << 16));
	} else {
		/* asicPdmaConfig(FALSE) tail: wait for both DMA engines idle,
		 * reset every ring pointer, then the fgResetHif=true path
		 * halHifSwInfoInit uses: sleep-protect on, halDefaultHifRst
		 * (connac hifRst is NULL), protect off. */
		uint64_t slp = MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_SLP_PROT;
		uint32_t busy = 0xffffffffu;
		uint32_t sv;

		for (uint32_t t = 0; t < 100u; t++) {
			busy = io->read32(io->context, glo);
			if ((busy & (MTK6785_WLAN_GLO_TX_DMA_BUSY |
			    MTK6785_WLAN_GLO_RX_DMA_BUSY)) == 0) {
				break;
			}
			io->delay_us(io->context, 1000u);
		}
		io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_RST_PTR,
		    0xffffffffu);
		sv = io->read32(io->context, slp);
		io->write32(io->context, slp, sv | MTK6785_WLAN_SLP_PROT_EN);
		for (uint32_t t = 0; t < 20000u; t++) {
			if ((io->read32(io->context, slp) &
			    MTK6785_WLAN_SLP_PROT_RDY) != 0) {
				break;
			}
			if ((t & 1023u) == 1023u) {
				io->delay_us(io->context, POLL_US);
			}
		}
		io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_HIF_RST, 0x20u);
		io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_HIF_RST, 0x30u);
		sv = io->read32(io->context, slp);
		io->write32(io->context, slp, sv & ~MTK6785_WLAN_SLP_PROT_EN);
		say(io, "wlan: pdma idle/rst done", busy,
		    io->read32(io->context, slp));
	}
}

/* HAL_ENABLE_FWDL -> asicEnableFWDownload (AXI): GLO_CFG bit 9. */
static void
fwdl_bypass(const struct mtk6785_wlan_io *io, bool on)
{
	uint64_t glo = MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_GLO_CFG;
	uint32_t v = io->read32(io->context, glo);

	if (on) {
		v |= MTK6785_WLAN_GLO_BYPASS_RING3;
	} else {
		v &= ~MTK6785_WLAN_GLO_BYPASS_RING3;
	}
	io->write32(io->context, glo, v);
	say(io, on ? "wlan: fwdl bypass on" : "wlan: fwdl bypass off", v, 0);
}

enum mtk6785_wlan_status
mtk6785_wlan_run(const struct mtk6785_wlan_io *io, const uint8_t *file, uint32_t size,
    struct mtk6785_wlan_report *rep)
{
	struct mtk6785_wlan_report none = { 0 };
	struct mtk6785_wlan_section sec[10];
	uint32_t count = 0, pkt_slot = 0;
	/* nicIncreaseCmdSeqNum (nic.c): full uint8_t pre-increment, first
	 * packet gets 1. Runs 1-3 sent 0,3-bit-masked seqs. */
	uint8_t seq = 0;
	bool seg[2] = { false, false };
	enum mtk6785_wlan_status status = MTK6785_WLAN_OK;

	if (!rep) {
		rep = &none;
	}
	*rep = none;
	rep->func_status = 0xffffffffu;
	if (!io || !io->pkt_va[0] || !io->pkt_va[1] || !io->pkt_va[2] || !io->pkt_va[3] ||
	    !io->rxpkt_va[0] || !io->rxpkt_va[1] || !io->dma_va[0] || !io->dma_va[1] ||
	    !io->dma_va[2] || !io->dma_va[3] || !io->dma_va[4]) {
		return MTK6785_WLAN_DMA;
	}
	rep->cfg_ack_status = 0xffffffffu;
	if (!mtk6785_wlan_parse(file, size, sec, 10, &count, &rep->chip_info, &rep->eco)) {
		say(io, "wlan: parse failed", size, 0);
		return MTK6785_WLAN_PARSE;
	}
	rep->sections = count;
	rep->start_ack_status = 0xffffffffu;
	say(io, "wlan: sections", count, rep->chip_info);
	snap_sync(io, "wlan: sync before func");

	/* 1. FUNC_CTRL(WIFI,on) = {01 06 02 00 03 01}, then wait (bounded, wall
	 * clock ~15 s) for its event {02 06 01 00 status} before downloading:
	 * the MCU powers WLAN and replies before the host starts FWDL (vendor
	 * wlanProbe -> wlanDownloadFW). */
	{
		static const uint8_t func_ctrl[6] = { 0x01, 0x06, 0x02, 0x00, 0x03, 0x01 };

		if (!io->btif_send_full || io->btif_send_full(io->context, func_ctrl, sizeof(func_ctrl)) != 0) {
			say(io, "wlan: func ctrl send failed", 0, 0);
			return MTK6785_WLAN_FUNC_CTRL;
		}
		say(io, "wlan: func ctrl sent", 0, 0);
		for (uint32_t t = 0; t < FUNC_WAIT_TRIES; t++) {
			uint32_t lsr = io->read32(io->context, MTK6785_WLAN_BTIF_LSR_PHYS);
			uint8_t evt[32];
			uint32_t evt_len = 0;

			if (lsr & MTK6785_WLAN_BTIF_LSR_DR) {
				if (io->btif_recv_full &&
				    io->btif_recv_full(io->context, evt, sizeof(evt), &evt_len) == 0 &&
				    evt_len >= 5 && evt[0] == 0x02 && evt[1] == 0x06 &&
				    evt[2] == 0x01 && evt[3] == 0x00) {
					rep->func_status = evt[4];
					say(io, "wlan: func ctrl evt", rep->func_status, evt_len);
					break;
				}
				say(io, "wlan: func rx other", lsr, evt_len);
			}
			if ((t % FUNC_LOG_EVERY) == FUNC_LOG_EVERY - 1) {
				say(io, "wlan: func wait", t + 1,
				    io->read32(io->context, MTK6785_WLAN_SYNC0_PHYS));
			}
			io->delay_us(io->context, 1000u);
		}
		snap_sync(io, "wlan: sync after func");
	}

	/* 2. CSR probe: the AXI HIF window must answer. */
	rep->csr_rev = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_HIF_SYS_REV);
	say(io, "wlan: hif sys rev", rep->csr_rev, 0);
	if (rep->csr_rev == 0xffffffffu) {
		status = MTK6785_WLAN_CSR;
		goto sync_and_event;
	}

	/* 3. Vendor order (wlanAdapterStart -> asicCapInit -> halHifSwInfoInit ->
	 * halWpdmaInitRing): asicCapInit's AXI branch writes CONN_HIF_ON_IRQ_ENA
	 * BIT(0), then nicpmSetDriverOwn, DmaShdlInit, pdmaSetup(FALSE) (with
	 * the HIF reset tail), all TX rings (SW 0/3/4 -> HW 0/15/3) and both RX
	 * rings (256x2352 / 16x3840), pdmaSetup(TRUE), dummy reg, then
	 * HAL_ENABLE_FWDL(TRUE). */
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_IRQ_ENA, 1u);
	say(io, "wlan: hif irq ena", io->read32(io->context,
	    MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_IRQ_ENA), 1u);
	rep->glo_before = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_GLO_CFG);
	driver_own(io);
	dmashdl_init(io);
	pdma_config(io, false);
	tx_desc_init(io, MTK6785_WLAN_HW_RING_DATA0);
	tx_desc_init(io, MTK6785_WLAN_HW_RING_CMD);
	tx_desc_init(io, MTK6785_WLAN_HW_RING_FWDL);
	ring_init_tx(io, MTK6785_WLAN_HW_RING_DATA0, 0);
	ring_init_tx(io, MTK6785_WLAN_HW_RING_CMD, 3);
	ring_init_tx(io, MTK6785_WLAN_HW_RING_FWDL, 4);
	rx_desc_init(io, 0);
	rx_desc_init(io, 1);
	ring_init_rx(io, 0, 0);
	ring_init_rx(io, 1, 1);
	pdma_config(io, true);
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DUMMY_CR, 0x13u);
	fwdl_bypass(io, true);
	{
		uint32_t grp0 = io->read32(io->context,
		    MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DMASHDL_GROUP0);

		say(io, "wlan: dmashdl grp0 after cfg", grp0, MTK6785_WLAN_DMASHDL_GROUP0_VAL);
		if (grp0 != MTK6785_WLAN_DMASHDL_GROUP0_VAL) {
			say(io, "wlan: dmashdl reassert", grp0, 0);
			dmashdl_init(io);
		}
	}
	snap_sync(io, "wlan: sync after rings");
	rep->glo_after = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_GLO_CFG);
	rep->int_msk = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_INT_MSK);

	/* 4. wlanSetChipEcoInfo: ACCESS_REG TOP_HVR, then (only if HVR
	 * succeeded, vendor else-if) TOP_FVR. */
	rep->ready_pre = io->read32(io->context, MTK6785_WLAN_SYNC0_PHYS);
	say(io, "wlan: ready pre", rep->ready_pre, MTK6785_WLAN_SYNC0_READY_MASK);
	if (chip_eco_info(io, seg, &seq, rep)) {
		say(io, "wlan: chip hvr/fvr", rep->top_hvr, rep->top_fvr);
	} else {
		say(io, "wlan: chip eco failed", rep->top_hvr, rep->top_fvr);
	}
	snap_sync(io, "wlan: sync after eco");

	/* 5. Sections in file order: WFDMA via ring 3, EMI via CPU memcpy. */
	for (uint32_t i = 0; i < count && status == MTK6785_WLAN_OK; i++) {
		const struct mtk6785_wlan_section *s = &sec[i];
		const uint8_t *data = file + s->data_off;

		say(io, "wlan: section", i, s->addr);
		say(io, "wlan: section len/feature", s->len, s->feature);
		if (s->feature & MTK6785_WLAN_FEATURE_EMI) {
			uint32_t off = s->addr & 0xffffffu;

			if (!io->emi_write || off > io->emi_size || s->len > io->emi_size - off) {
				say(io, "wlan: emi section out of window", off, s->len);
				rep->failed_section = i;
				status = MTK6785_WLAN_EMI;
				break;
			}
			/* Vendor toggles the EMI MPU region off/on around the
			 * copy; stage A locked region 27 for XNU, and v7's copy
			 * + readback verified it is writable, so no toggle. */
			if (!io->emi_write || !io->emi_write(io->context, off, data, s->len)) {
				say(io, "wlan: emi write failed", off, s->len);
				rep->failed_section = i;
				status = MTK6785_WLAN_EMI;
				break;
			}
			say(io, "wlan: emi copied", off, s->len);
			continue;
		}
		/* DOWNLOAD_CONFIG (CID 1, 12-byte payload). */
		{
			uint8_t cfg[12];
			uint8_t cseq = ++seq;
			uint32_t total, slot = pkt_slot++ % MTK6785_WLAN_PKT_COUNT;
			st32(cfg + 0, s->addr);
			st32(cfg + 4, s->len);
			st32(cfg + 8, mtk6785_wlan_data_mode(s->feature));
			total = mtk6785_wlan_build_packet(io->pkt_va[slot], MTK6785_WLAN_PKT_SIZE,
			    1, cseq, cfg, sizeof(cfg));
			say(io, "wlan: cfg len/mode", total, ld32(cfg + 8));
			say(io, "wlan: cfg pkt w0/h0", ld32(io->pkt_va[slot]),
			    ld32(io->pkt_va[slot] + 32));
			say(io, "wlan: cfg pkt addr/mode", ld32(io->pkt_va[slot] + 64),
			    ld32(io->pkt_va[slot] + 72));
			if (!total || ring_send(io, MTK6785_WLAN_HW_RING_FWDL, total, slot, rep) != MTK6785_WLAN_OK) {
				rep->failed_section = i;
				status = MTK6785_WLAN_RING_TIMEOUT;
				break;
			}
			rep->cfg_ack_status = rx_wait_cmd_result(io, seg, rep, cseq);
			say(io, "wlan: cfg ack", cseq, rep->cfg_ack_status);
			snap_sync(io, "wlan: sync after cfg ack");
			if (rep->cfg_ack_status != 0) {
				rep->failed_section = i;
				status = MTK6785_WLAN_CMD_FAIL;
				break;
			}
		}
		/* Data chunks (CID 0), 2048 bytes each. */
		for (uint32_t off = 0; off < s->len; off += MTK6785_WLAN_CMD_PKT) {
			uint32_t chunk = s->len - off > MTK6785_WLAN_CMD_PKT ?
			    MTK6785_WLAN_CMD_PKT : s->len - off;
			uint32_t slot = pkt_slot++ % MTK6785_WLAN_PKT_COUNT;
			uint32_t total = mtk6785_wlan_build_packet(io->pkt_va[slot], MTK6785_WLAN_PKT_SIZE,
			    0, ++seq, data + off, chunk);

			if (!total || ring_send(io, MTK6785_WLAN_HW_RING_FWDL, total, slot, rep) != MTK6785_WLAN_OK) {
				say(io, "wlan: chunk stuck", i, off);
				rep->failed_section = i;
				status = MTK6785_WLAN_RING_TIMEOUT;
				break;
			}
			rx_drain(io, 1, &seg[1], rep, NULL);
			rx_drain(io, 0, &seg[0], rep, NULL);
		}
	}

	/* 6. INIT_CMD_ID_WIFI_START (CID 2). Vendor
	 * wlanConnacFormatDownload: ram_entry = wlanDetectRamEntry = 0 (no
	 * region has DOWNLOAD_CONFIG_VALID_RAM_ENTRY BIT(5)) -> fgEnable
	 * FALSE, so no START_OVERRIDE_START_ADDRESS. fgIsSupportDelayCal is
	 * TRUE for every non-6632 chip -> START_DELAY_CALIBRATION BIT(1) =
	 * 0x2. PDA_N9 (ucPDA 0) -> no START_WORKING_PDA_OPTION.
	 * u4Address = ram_entry = 0. No retry: wlanConfigWifiFuncStatus fails
	 * the download on any mismatch. */
	uint8_t start_seq = 0;
	uint32_t start_ack = 0xffffffffu;
	if (status == MTK6785_WLAN_OK) {
		static const uint8_t start_payload[8] = {
			0x02, 0x00, 0x00, 0x00,	/* u4Override = START_DELAY_CALIBRATION */
			0x00, 0x00, 0x00, 0x00,	/* u4Address = 0 */
		};
		uint32_t slot = pkt_slot++ % MTK6785_WLAN_PKT_COUNT;
		uint32_t total;

		start_seq = ++seq;
		total = mtk6785_wlan_build_packet(io->pkt_va[slot], MTK6785_WLAN_PKT_SIZE,
		    2, start_seq, start_payload, sizeof(start_payload));
		say(io, "wlan: wifi start", total, start_seq);
		if (!total || ring_send(io, MTK6785_WLAN_HW_RING_FWDL, total, slot, rep) != MTK6785_WLAN_OK) {
			status = MTK6785_WLAN_RING_TIMEOUT;
		} else {
			start_ack = rx_wait_cmd_result(io, seg, rep, start_seq);
			say(io, "wlan: start ack", start_seq, start_ack);
			snap_sync(io, "wlan: sync after start ack");
			if (start_ack != 0) {
				status = MTK6785_WLAN_CMD_FAIL;
			}
		}
	}
	rep->start_ack_status = start_ack;

	/* 7. HAL_ENABLE_FWDL(FALSE): clear bypass_dmashdl_txring3 right after
	 * downloadFirmware returns and before wlanCheckWifiFunc polls ready. */
	fwdl_bypass(io, false);

sync_and_event:
	/* 8. Unified post-start poll (~10 s wall, early exit when ready): each
	 * iteration drains both RX rings (a late CMD_RESULT for the start seq
	 * updates the ack), then reads SW_SYNC0 and logs a time series every
	 * START_LOG_EVERY (~0.5 s) with DBGCR01, mailbox, TX/RX indices. */
	{
		uint8_t want_start = start_seq;
		uint32_t t;

		for (t = 0; t < START_POLL_TRIES; t++) {
			uint32_t ack = 0xffffffffu;

			if (want_start) {
				struct rx_expect exp = { 0 };

				exp.cmd_seq = want_start;
				exp.cmd_ack = &ack;
				rx_drain(io, 1, &seg[1], rep, &exp);
			}
			rx_drain(io, 0, &seg[0], rep, NULL);
			if (ack != 0xffffffffu && start_ack == 0xffffffffu) {
				start_ack = ack;
			}
			rep->sync0 = io->read32(io->context, MTK6785_WLAN_SYNC0_PHYS);
			if ((rep->sync0 & MTK6785_WLAN_SYNC0_READY_MASK) == MTK6785_WLAN_SYNC0_READY_MASK) {
				break;
			}
			if ((t % START_LOG_EVERY) == START_LOG_EVERY - 1) {
				say(io, "wlan: poll sync0/mailbox", rep->sync0,
				    io->read32(io->context,
				    MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_WF_MAILBOX_DBG));
				say(io, "wlan: poll dbgcr/irq", io->read32(io->context,
				    MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DBGCR01),
				    io->read32(io->context,
				    MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_IRQ_STAT));
				say(io, "wlan: poll rx didx",
				    io->read32(io->context, rx_ctrl_pa(0, 3)),
				    io->read32(io->context, rx_ctrl_pa(1, 3)));
				say(io, "wlan: poll lpctl/txdidx",
				    io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_LPCTL),
				    io->read32(io->context, tx_ctrl_pa(MTK6785_WLAN_HW_RING_FWDL, 3)));
			}
			io->delay_us(io->context, 1000u);
		}
		say(io, "wlan: poll done", t, rep->sync0);
	}
	if (start_ack != 0xffffffffu) {
		rep->start_ack_status = start_ack;
	}
	/* Diagnostics: TOP/STRAP/DBGCR/mailbox/interrupt status, TX/RX indices,
	 * first descriptor of each RX ring, ownership + scheduler state. */
	rep->top_hcr = io->read32(io->context, MTK6785_WLAN_TOP_CFG_PHYS + MTK6785_WLAN_TOP_HCR);
	rep->strap = io->read32(io->context, MTK6785_WLAN_TOP_CFG_PHYS + MTK6785_WLAN_STRAP_STA);
	say(io, "wlan: top hcr/strap", rep->top_hcr, rep->strap);
	rep->dbgcr = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DBGCR01);
	rep->mailbox = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_WF_MAILBOX_DBG);
	rep->irq_stat = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_IRQ_STAT);
	rep->mcu2host_sta = io->read32(io->context,
	    MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_MCU2HOST_SW_INT_STA);
	say(io, "wlan: dbgcr/mailbox", rep->dbgcr, rep->mailbox);
	say(io, "wlan: irqstat/mcu2host", rep->irq_stat, rep->mcu2host_sta);
	rep->int_sta = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_INT_STA);
	/* kalDevReadIntStatus clears by writing the value back. */
	io->write32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_INT_STA, rep->int_sta);
	say(io, "wlan: int sta", rep->int_sta, rep->int_msk);
	rep->tx_didx0 = io->read32(io->context, tx_ctrl_pa(MTK6785_WLAN_HW_RING_DATA0, 3));
	rep->tx_didx3 = io->read32(io->context, tx_ctrl_pa(MTK6785_WLAN_HW_RING_FWDL, 3));
	rep->tx_didx15 = io->read32(io->context, tx_ctrl_pa(MTK6785_WLAN_HW_RING_CMD, 3));
	rep->rx0_didx = io->read32(io->context, rx_ctrl_pa(0, 3));
	rep->rx1_didx = io->read32(io->context, rx_ctrl_pa(1, 3));
	say(io, "wlan: tx didx 0/3", rep->tx_didx0, rep->tx_didx3);
	say(io, "wlan: tx didx 15/rx0", rep->tx_didx15, rep->rx0_didx);
	say(io, "wlan: rx1 didx/rx cidx", rep->rx1_didx,
	    io->read32(io->context, rx_ctrl_pa(0, 2)));
	{
		for (uint32_t r = 0; r < 2u; r++) {
			uint32_t *d0 = (uint32_t *)io->dma_va[MTK6785_WLAN_DMA_RX0 + r];

			dma_inval(d0, 32);
			say(io, r == 0 ? "wlan: rx0 desc0 w0/w1" : "wlan: rx1 desc0 w0/w1",
			    d0[0], d0[1]);
		}
	}
	say(io, "wlan: diag lpctl/status",
	    io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_LPCTL),
	    io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DMASHDL_STATUS));
	say(io, "wlan: diag grp0/gp0",
	    io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DMASHDL_GROUP0),
	    io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_DMASHDL_STATUS_GP0));
	rep->glo_end = io->read32(io->context, MTK6785_WLAN_HIF_PHYS + MTK6785_WLAN_GLO_CFG);
	say(io, "wlan: glo end", rep->glo_end, 0);
	say(io, "wlan: sync0", rep->sync0, rep->packets_sent);
	if (status == MTK6785_WLAN_OK &&
	    (rep->sync0 & MTK6785_WLAN_SYNC0_READY_MASK) != MTK6785_WLAN_SYNC0_READY_MASK) {
		status = MTK6785_WLAN_SYNC_TIMEOUT;
	}
	/* FUNC_CTRL event: normally consumed before the download (step 1). Only
	 * touch BTIF here when LSR DR says a byte is actually waiting, so the
	 * read cannot block ~29 s on an empty FIFO. */
	{
		uint8_t evt[32];
		uint32_t evt_len = 0;
		uint32_t lsr = io->read32(io->context, MTK6785_WLAN_BTIF_LSR_PHYS);

		if (rep->func_status == 0xffffffffu && (lsr & MTK6785_WLAN_BTIF_LSR_DR) &&
		    io->btif_recv_full && io->btif_recv_full(io->context, evt, sizeof(evt), &evt_len) == 0 &&
		    evt_len >= 5 && evt[0] == 0x02 && evt[1] == 0x06 && evt[2] == 0x01 && evt[3] == 0x00) {
			rep->func_status = evt[4];
		}
		say(io, "wlan: func ctrl evt", rep->func_status, evt_len);
		if (status == MTK6785_WLAN_OK && rep->func_status != 0) {
			status = MTK6785_WLAN_FUNC_EVENT;
		}
	}
	return status;
}
