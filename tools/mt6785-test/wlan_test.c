/* Host test: fake AXI CSR window + rings for stage E2 (WLAN FW download). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hakios.mtk6785_wlan.h"

#define CSR_PA 0x18000000ULL

static uint8_t rxpkt_pool[256u * 2352u];  /* RX ring 0 packets */
static uint8_t rxpkt1_pool[16u * 3840u];  /* RX ring 1 packets (FWDL status port) */

struct fake {
	uint32_t csr[0x40000]; /* whole 1 MiB CSR window by word index */
	uint8_t ring0[4096], ring3[4096], ring15[4096], rx0[4096], rx1[4096];
	uint8_t pkt[4][4096];
	uint8_t emi[0x400000];
	uint8_t func_cmd[16];
	uint32_t func_len;
	bool saw_func;
	bool saw_start;
	bool stall_ring;
	bool recv_done;
	bool tx_before_recv;
	uint32_t pkts;
	uint32_t last_len;
	uint8_t last_cid;
	uint16_t last_pend_count, last_pend_pq, last_hdr_count, last_hdr_pq;
	uint8_t seqs[64];
	uint32_t nseqs;
	uint32_t emi_copies;
	uint32_t hvr_addr, fvr_addr;
	uint32_t hvr_data, fvr_data;
	uint32_t posted1;
	uint8_t start_payload[8];
};

static uint64_t
pa_of(const struct fake *f, const void *p)
{
	if (p >= (const void *)f->ring0 && p < (const void *)(f->ring0 + sizeof(f->ring0))) {
		return 0xC0005000ULL + (uint64_t)((const uint8_t *)p - f->ring0);
	}
	if (p >= (const void *)f->ring3 && p < (const void *)(f->ring3 + sizeof(f->ring3))) {
		return 0xC0000000ULL + (uint64_t)((const uint8_t *)p - f->ring3);
	}
	if (p >= (const void *)f->ring15 && p < (const void *)(f->ring15 + sizeof(f->ring15))) {
		return 0xC0001000ULL + (uint64_t)((const uint8_t *)p - f->ring15);
	}
	if (p >= (const void *)f->rx0 && p < (const void *)(f->rx0 + sizeof(f->rx0))) {
		return 0xC0002000ULL + (uint64_t)((const uint8_t *)p - f->rx0);
	}
	if (p >= (const void *)f->rx1 && p < (const void *)(f->rx1 + sizeof(f->rx1))) {
		return 0xC0012000ULL + (uint64_t)((const uint8_t *)p - f->rx1);
	}
	if (p >= (const void *)rxpkt_pool && p < (const void *)(rxpkt_pool + sizeof(rxpkt_pool))) {
		return 0xC0007000ULL + (uint64_t)((const uint8_t *)p - rxpkt_pool);
	}
	if (p >= (const void *)rxpkt1_pool && p < (const void *)(rxpkt1_pool + sizeof(rxpkt1_pool))) {
		return 0xC0087000ULL + (uint64_t)((const uint8_t *)p - rxpkt1_pool);
	}
	return 0xC0003000ULL + (uint64_t)((const uint8_t *)p - &f->pkt[0][0]);
}

static const uint8_t *
pkt_at(struct fake *f, uint64_t pa)
{
	return &f->pkt[0][0] + (pa - 0xC0003000ULL);
}

/* Post an INIT_WIFI_EVENT into the next RX ring 1 descriptor with DMADONE
 * set and DIDX = next free, like the real WPDMA would. */
static uint8_t *
rx1_post(struct fake *f)
{
	uint32_t idx = f->posted1++ % MTK6785_WLAN_RX1_SIZE;
	uint8_t *pkt = rxpkt1_pool + (size_t)idx * MTK6785_WLAN_RX1_BUF;
	uint32_t *desc = (uint32_t *)(f->rx1 + idx * 16);
	uint32_t didx = (idx + 1) % MTK6785_WLAN_RX1_SIZE;

	memset(pkt, 0, 64);
	desc[1] |= (1u << 31) | (1u << 30); /* DMADONE | LastSec0 */
	/* RX ring 1 DIDX register: 0x4000 + 0x400 + 1*0x10 + 0xc */
	f->csr[(0x4000u + 0x400u + 0x10u + 0xcu) / 4] = didx;
	return pkt;
}

static void
rx_post_result(struct fake *f, uint8_t seq)
{
	uint8_t *pkt = rx1_post(f);

	pkt[16 + 4] = 1;   /* INIT_EVENT_ID_CMD_RESULT */
	pkt[16 + 5] = seq; /* ucSeqNum */
	pkt[16 + 8] = 0;   /* ucStatus */
}

static void
rx_post_access(struct fake *f, uint8_t seq, uint32_t addr, uint32_t data)
{
	uint8_t *pkt = rx1_post(f);

	pkt[16 + 4] = 2;   /* INIT_EVENT_ID_ACCESS_REG */
	pkt[16 + 5] = seq;
	pkt[24] = (uint8_t)addr;
	pkt[25] = (uint8_t)(addr >> 8);
	pkt[26] = (uint8_t)(addr >> 16);
	pkt[27] = (uint8_t)(addr >> 24);
	pkt[28] = (uint8_t)data;
	pkt[29] = (uint8_t)(data >> 8);
	pkt[30] = (uint8_t)(data >> 16);
	pkt[31] = (uint8_t)(data >> 24);
}

static uint32_t
ld32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t
frd(void *ctx, uint64_t pa)
{
	struct fake *f = ctx;

	if (pa >= CSR_PA && pa < CSR_PA + 0x100000) {
		return f->csr[(pa - CSR_PA) / 4];
	}
	return 0xffffffffu;
}

static void
fwr(void *ctx, uint64_t pa, uint32_t v)
{
	struct fake *f = ctx;
	uint32_t off;

	if (pa < CSR_PA || pa >= CSR_PA + 0x100000) {
		return;
	}
	f->csr[(pa - CSR_PA) / 4] = v;
	off = (uint32_t)(pa - CSR_PA);
	/* Sleep-protect handshake: report ready as soon as EN is set. */
	if (off == 0x4000u + 0x154u) {
		f->csr[(pa - CSR_PA) / 4] = v | (1u << 16);
	}
	/* LPCTL: CLR_OWN (bit1) clears SET_OWN (bit0). */
	if (off == 0x4000u + 0x3000u && (v & (1u << 1))) {
		f->csr[(pa - CSR_PA) / 4] = v & ~1u;
	}
	/* TX ring 3 CIDX writes: emulate the DMA fetch completing at once.
	 * CIDX=0 is the ring-init write, not a publish (publishes start at 1). */
	if (off == 0x4000u + 0x300u + 3u * 0x10u + 8u && v != 0) {
		uint32_t slot = (v + 255) % 256;
		uint32_t w1 = ((uint32_t *)f->ring3)[slot * 4 + 1];
		const uint8_t *pkt;

		f->pkts++;
		if (f->stall_ring) {
			return;
		}
		if (!f->recv_done) {
			f->tx_before_recv = true;
		}
		pkt = pkt_at(f, ((uint32_t *)f->ring3)[slot * 4]);
		f->last_len = (w1 >> 16) & 0x3fffu;
		f->last_pend_count = (uint16_t)(pkt[0] | (pkt[1] << 8));
		f->last_pend_pq = (uint16_t)(pkt[2] | (pkt[3] << 8));
		f->last_hdr_count = (uint16_t)(pkt[32] | (pkt[33] << 8));
		f->last_hdr_pq = (uint16_t)(pkt[34] | (pkt[35] << 8));
		if (f->nseqs < 64) {
			f->seqs[f->nseqs++] = pkt[39];
		}
		f->last_cid = pkt[36];
		if (f->last_cid == 1 || f->last_cid == 2) {
			rx_post_result(f, pkt[39]);
		} else if (f->last_cid == 3) {
			uint32_t addr = ld32(pkt + 64 + 4);

			if (addr == MTK6785_WLAN_CHIP_TOP_HVR) {
				rx_post_access(f, pkt[39], addr, f->hvr_data);
			} else if (addr == MTK6785_WLAN_CHIP_TOP_FVR) {
				rx_post_access(f, pkt[39], addr, f->fvr_data);
			}
		}
		if (f->last_cid == 2) {
			/* v9: payload is u4Override (LE) + u4Address (LE). */
			memcpy(f->start_payload, pkt + 64, sizeof(f->start_payload));
			f->saw_start = true;
			f->csr[(0x180c1140ULL - CSR_PA) / 4] |= 0x6u;
		}
		f->csr[(pa - CSR_PA) / 4 + 1] = v; /* DIDX follows CIDX */
	}
}

static void
fdelay(void *ctx, unsigned us)
{
	(void)ctx;
	(void)us;
}

static void
flog(void *ctx, const char *what, uint32_t a, uint32_t b)
{
	(void)ctx;
	printf("  %s %#x %#x\n", what, a, b);
}

static int
fsend(void *ctx, const uint8_t *cmd, uint32_t len)
{
	struct fake *f = ctx;

	memcpy(f->func_cmd, cmd, len);
	f->func_len = len;
	f->saw_func = len == 6 && cmd[0] == 1 && cmd[1] == 6 && cmd[2] == 2;
	return f->saw_func ? 0 : -1;
}

static int
frecv(void *ctx, uint8_t *evt, uint32_t room, uint32_t *len)
{
	struct fake *f = ctx;
	static const uint8_t want[5] = { 0x02, 0x06, 0x01, 0x00, 0x00 };

	(void)room;
	memcpy(evt, want, sizeof(want));
	*len = sizeof(want);
	f->recv_done = true;
	return 0;
}

static bool
femi(void *ctx, uint32_t off, const uint8_t *data, uint32_t len)
{
	struct fake *f = ctx;

	memcpy(f->emi + off, data, len);
	f->emi_copies++;
	return true;
}

static void
st32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* Synthetic firmware: section 0 = 100 B WFDMA @0x57000 feature 0x07,
 * section 1 = 50 B EMI @0xf0177000 feature 0x80, then tailers. */
static uint32_t
build_fw(uint8_t *buf, uint32_t cap)
{
	uint32_t data = 150;
	uint32_t base = 0x1000; /* gap after data, like the release-info blob */
	uint8_t *c;

	assert(cap > base + 2 * 40 + 36);
	memset(buf, 0xA5, cap);
	for (uint32_t i = 0; i < 100; i++) {
		buf[i] = (uint8_t)i;
	}
	for (uint32_t i = 0; i < 50; i++) {
		buf[100 + i] = (uint8_t)(0xF0u + i);
	}
	/* region 0 tailer */
	st32(buf + base + 16, 0x00057000);
	st32(buf + base + 20, 100);
	buf[base + 24] = 0x07;
	/* region 1 tailer */
	st32(buf + base + 40 + 16, 0xf0177000);
	st32(buf + base + 40 + 20, 50);
	buf[base + 40 + 24] = 0x80;
	/* common tailer */
	c = buf + base + 80;
	c[0] = 7; /* chip */
	c[1] = 0; /* eco */
	c[2] = 2; /* regions */
	c[3] = 2; /* fmtver */
	c[4] = 1; /* fmtflag */
	(void)data;
	return base + 80 + 36;
}

static void
wire(struct mtk6785_wlan_io *io, struct fake *f)
{
	io->context = f;
	io->dma_va[MTK6785_WLAN_DMA_TX_SW0] = f->ring0;
	io->dma_va[MTK6785_WLAN_DMA_TX_SW3] = f->ring15;
	io->dma_va[MTK6785_WLAN_DMA_TX_SW4] = f->ring3;
	io->dma_va[MTK6785_WLAN_DMA_RX0] = f->rx0;
	io->dma_va[MTK6785_WLAN_DMA_RX1] = f->rx1;
	io->dma_pa[MTK6785_WLAN_DMA_TX_SW0] = pa_of(f, f->ring0);
	io->dma_pa[MTK6785_WLAN_DMA_TX_SW3] = pa_of(f, f->ring15);
	io->dma_pa[MTK6785_WLAN_DMA_TX_SW4] = pa_of(f, f->ring3);
	io->dma_pa[MTK6785_WLAN_DMA_RX0] = pa_of(f, f->rx0);
	io->dma_pa[MTK6785_WLAN_DMA_RX1] = pa_of(f, f->rx1);
	for (uint32_t i = 0; i < 4; i++) {
		io->pkt_pa[i] = pa_of(f, f->pkt[i]);
		io->pkt_va[i] = f->pkt[i];
	}
	io->rxpkt_pa[0] = pa_of(f, rxpkt_pool);
	io->rxpkt_va[0] = rxpkt_pool;
	io->rxpkt_pa[1] = pa_of(f, rxpkt1_pool);
	io->rxpkt_va[1] = rxpkt1_pool;
}

int
main(void)
{
	static uint8_t fw[0x2000];
	static struct fake f;
	struct mtk6785_wlan_io io = { &f, frd, fwr, fdelay, flog, fsend, frecv, femi,
	    { 0 }, { NULL }, { 0 }, { NULL }, { 0 }, { NULL }, 0x400000 };
	struct mtk6785_wlan_report rep;
	enum mtk6785_wlan_status st;
	uint32_t size = build_fw(fw, sizeof(fw));

	assert(mtk6785_wlan_data_mode(0x07) == 0x8000000fu);
	assert(mtk6785_wlan_data_mode(0x80) == 0x80000000u);
	assert(mtk6785_wlan_data_mode(0x00) == 0x80000000u);

	f.hvr_data = 0x0102a1b2u;
	f.fvr_data = 0x0000c3d4u;
	wire(&io, &f);

	st = mtk6785_wlan_run(&io, fw, size, &rep);
	printf("run: status %d packets %u sync0 %#x func %#x hvr %#x fvr %#x\n",
	    st, rep.packets_sent, rep.sync0, rep.func_status, rep.top_hvr, rep.top_fvr);
	assert(st == MTK6785_WLAN_OK);
	assert(rep.sections == 2 && rep.chip_info == 7);
	assert(f.saw_func && !f.tx_before_recv);
	assert(f.saw_start);
	assert(rep.func_status == 0);
	assert((rep.sync0 & 0x6u) == 0x6u);
	/* HVR + FVR ACCESS_REG + 1 config + 1 chunk (100 B) + 1 start = 5
	 * ring packets; EMI is a memcpy. */
	assert(rep.packets_sent == 5);
	assert(f.pkts == 5);
	assert(rep.top_hvr == 0x0102a1b2u && rep.top_fvr == 0x0000c3d4u);
	assert(rep.rx_events == 4 && rep.cfg_ack_status == 0);
	assert(rep.start_ack_status == 0);
	assert(rep.last_evt_eid == 1 && rep.last_evt_status == 0);
	assert(f.emi_copies == 1);
	assert(f.emi[0x177000] == 0xF0 && f.emi[0x177000 + 49] == (uint8_t)(0xF0 + 49));
	/* last packet was WIFI_START: pend count = 64+8, hdr = 72-32 */
	assert(f.last_len == 72);
	assert(f.last_pend_count == 72 && f.last_pend_pq == 0x8000);
	assert(f.last_hdr_count == 40 && f.last_cid == 2);
	/* v9: vendor wlanConfigWifiFunc sets START_DELAY_CALIBRATION BIT(1)
	 * (fgIsSupportDelayCal TRUE for non-6632), no START_ADDRESS override
	 * (ram_entry 0), no PDA option (PDA_N9), address 0. */
	assert(ld32(f.start_payload + 0) == 0x2u);
	assert(ld32(f.start_payload + 4) == 0x0u);
	/* seq is a full-byte pre-increment starting at 1; INIT_HIF_TX_HEADER
	 * u2PQ_ID stays 0. */
	assert(f.nseqs == 5 && f.seqs[0] == 1 && f.seqs[1] == 2 &&
	    f.seqs[2] == 3 && f.seqs[3] == 4 && f.seqs[4] == 5);
	assert(f.last_hdr_pq == 0);
	assert((rep.glo_after & (1u << 9)) != 0); /* bypass bit on after rings */
	assert((rep.glo_after & (1u << 0)) != 0 && (rep.glo_after & (1u << 2)) != 0);
	assert((rep.glo_end & (1u << 9)) == 0); /* HAL_ENABLE_FWDL(FALSE) clears it */
	assert(rep.int_msk == 0x20080093u);
	/* asicCapInit AXI branch enables CONN_HIF_ON_IRQ_ENA (0x7008) BIT(0). */
	assert(f.csr[0x7008u / 4] == 1u);
	/* v5: vendor order programs LPCTL driver-own and the DMASHDL scheduler. */
	assert(f.csr[0x7000u / 4] == MTK6785_WLAN_LP_OWN_CLR);
	assert(f.csr[0x6020u / 4] == MTK6785_WLAN_DMASHDL_GROUP0_VAL);
	assert(f.csr[0x601cu / 4] == (MTK6785_WLAN_DMASHDL_PKTMAX_PLE |
	    MTK6785_WLAN_DMASHDL_PKTMAX_PSE));
	/* v8 corrected offsets: PAUSE_TX_Q 0x4224, MCU2HOST_SW_INT_ENA 0x41f4,
	 * RX thresholds 0x4260/0x4264 = 2|(2<<16). */
	assert(f.csr[0x4224u / 4] == 0u);
	assert(f.csr[0x41f4u / 4] == MTK6785_WLAN_ERROR_DETECT_MASK);
	assert(f.csr[0x4260u / 4] == (2u | (2u << 16)));
	assert(f.csr[0x4264u / 4] == (2u | (2u << 16)));
	/* v8 rings: RX ring0 256x2352, RX ring1 16x3840; TX ext by SW index. */
	assert(f.csr[(0x4000u + 0x400u + 0u) / 4] == (uint32_t)io.dma_pa[MTK6785_WLAN_DMA_RX0]);
	assert(f.csr[(0x4000u + 0x400u + 4u) / 4] == MTK6785_WLAN_RX0_SIZE);
	assert(f.csr[(0x4000u + 0x400u + 0x10u) / 4] == (uint32_t)io.dma_pa[MTK6785_WLAN_DMA_RX1]);
	assert(f.csr[(0x4000u + 0x400u + 0x14u) / 4] == MTK6785_WLAN_RX1_SIZE);
	assert(f.csr[(0x4000u + 0x500u + 0u) / 4] == 0u);
	assert(f.csr[(0x4000u + 0x500u + 3u * 4u) / 4] == 0u);
	assert(f.csr[(0x4000u + 0x500u + 4u * 4u) / 4] == 0u);
	/* TXD cells start with DMADONE=1 (unused cmd ring15 slot0 still 1). */
	assert(((uint32_t *)f.ring15)[1] == (1u << 31));
	/* RX desc0 ring0 untouched: SDLen0 = 2352, DMADONE=0. */
	assert(((uint32_t *)f.rx0)[1] == (MTK6785_WLAN_RX0_BUF << 16));
	/* RX ring1 desc0 after drain: restored SDPtr0/SDLen0=3840, DMADONE=0. */
	assert(((uint32_t *)f.rx1)[1] == (MTK6785_WLAN_RX1_BUF << 16));

	/* Truncated file is rejected before anything is sent. */
	{
		static struct fake f2;
		struct mtk6785_wlan_io io2 = io;
		struct mtk6785_wlan_report rep2;

		memset(&f2, 0, sizeof(f2));
		wire(&io2, &f2);
		st = mtk6785_wlan_run(&io2, fw, 40, &rep2);
		assert(st == MTK6785_WLAN_PARSE);
		assert(!f2.saw_func);
	}

	/* FUNC_CTRL event is consumed BEFORE the first download packet. */
	{
		static struct fake f3;
		struct mtk6785_wlan_io io3 = io;
		struct mtk6785_wlan_report rep3;

		memset(&f3, 0, sizeof(f3));
		f3.hvr_data = 0x0102a1b2u;
		f3.fvr_data = 0x0000c3d4u;
		wire(&io3, &f3);
		st = mtk6785_wlan_run(&io3, fw, size, &rep3);
		assert(st == MTK6785_WLAN_OK && rep3.func_status == 0);
		assert(rep3.packets_sent == 5 && rep3.start_ack_status == 0);
		assert(rep3.sync0 == 0x6u);
		assert(!f3.tx_before_recv);
	}

	/* Different HVR/FVR values are returned as-is. */
	{
		static struct fake f4;
		struct mtk6785_wlan_io io4 = io;
		struct mtk6785_wlan_report rep4;

		memset(&f4, 0, sizeof(f4));
		f4.hvr_data = 0x11223344u;
		f4.fvr_data = 0x55667788u;
		wire(&io4, &f4);
		st = mtk6785_wlan_run(&io4, fw, size, &rep4);
		assert(st == MTK6785_WLAN_OK);
		assert(rep4.top_hvr == 0x11223344u && rep4.top_fvr == 0x55667788u);
	}

	puts("wlan_test: ok");
	return 0;
}
