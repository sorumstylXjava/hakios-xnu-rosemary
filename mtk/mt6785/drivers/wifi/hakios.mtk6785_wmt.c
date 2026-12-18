/*
 * BTIF + STP mandatory mode + PDA patch download for the MT6785 CONNSYS MCU.
 * Vendor order (wmt_ic_soc.c mtk_wcn_soc_sw_init(), platform/mt6785.c pda_dl_patch_flag=1):
 *   BTIF hw init -> PDA patch config+body -> init_table_3 (WMT reset) ->
 *   SET_CHIP_ID 0x6785 (PLATFORM_SOC_CHIP) -> QUERY_A_DIE ->
 *   stage E1: _wmt_soc_mode_ctrl() full-mode switch and a full-mode QUERY_STP.
 * Every poll is bounded; nothing here sleeps on the MCU forever.
 */
#include "hakios.mtk6785_wmt.h"

/* mt6785.dts btif@1100c000; regs/drivers/misc/mediatek/btif/common/plat_inc/btif_priv.h */
#define BTIF_PHYS        0x1100c000ULL
#define BTIF_THR_RBR     0x00
#define BTIF_IER         0x04
#define BTIF_FIFOCTRL    0x08
#define BTIF_FAKELCR     0x0c
#define BTIF_LSR         0x14
#define BTIF_DMA_EN      0x4c
#define BTIF_TRI_LVL     0x60
#define BTIF_WAK         0x64
#define BTIF_HANDSHAKE   0x6c

#define IER_RXFEN        (1u << 0)
#define IER_TXEEN        (1u << 1)
#define FIFO_CLR_RX      (1u << 1)
#define FIFO_CLR_TX      (1u << 2)
#define LSR_DR           (1u << 0)
#define LSR_THRE         (1u << 5)
#define LSR_TEMT         (1u << 6)
#define DMA_EN_RX        (1u << 0)
#define DMA_EN_TX        (1u << 1)
#define DMA_EN_AUTORST   (1u << 2)
#define TRI_LVL_TX8_RX1  ((8u << 0) | (1u << 4)) /* BTIF_TX_FIFO_THRE=8, RX_THRE=1, loopback off */

/* mt6785.dts infracfg_ao@10001000, clk-mt6785.c GATE_INFRA0(INFRACFG_AO_BTIF_CG, shift 31).
 * setclr ops: enable = write the bit to CLR (0x84), STA at 0x90, bit31 set means gated. */
#define INFRA_PHYS       0x10001000ULL
#define INFRA0_CG_SET    0x80
#define INFRA0_CG_CLR    0x84
#define INFRA0_CG_STA    0x90
#define BTIF_CG_BIT      (1u << 31)

#define WMT_TASK         4u    /* STP_TASK_INDX for WMT */
#define BTIF_POLL_US     100u
#define BYTE_TRIES       5000u /* 500 ms per byte at 100 us/poll */
#define FRAME_TRIES      20000u /* 2 s for the first byte: vendor WMT_LIB_RX_TIMEOUT (wmt_lib.h:72) */
#define DRAIN_TRIES      10000u
#define PDA_FRAG_SIZE    1000u /* vendor DEFAULT_PATCH_FRAG_SIZE (wmt_ic_soc.c:53) */
#define PDA_RX_TRIES     3000u /* 300 ms watch for bytes the MCU sends after the PDA body */
#define HDR_TRIES        200u

static uint32_t
rd32(const struct mtk6785_wmt_io *io, uint64_t pa)
{
	return io->read32(io->context, pa);
}

static void
wr32(const struct mtk6785_wmt_io *io, uint64_t pa, uint32_t value)
{
	io->write32(io->context, pa, value);
}

static void
say(const struct mtk6785_wmt_io *io, const char *what, uint32_t a, uint32_t b)
{
	if (io->log) {
		io->log(io->context, what, a, b);
	}
}

/* hal_btif_raise_wak_sig (btif_plat.c:1131): WAK low ~128-160 us, then high. */
static void
btif_wake(const struct mtk6785_wmt_io *io)
{
	uint64_t wak = BTIF_PHYS + BTIF_WAK;

	wr32(io, wak, rd32(io, wak) & ~1u);
	io->delay_us(io->context, 160);
	wr32(io, wak, rd32(io, wak) | 1u);
	io->delay_us(io->context, 1000);
}

static bool
btif_write(const struct mtk6785_wmt_io *io, const uint8_t *bytes, uint32_t length, uint32_t *sent)
{
	uint32_t at = 0;

	while (at < length) {
		bool ready = false;

		for (uint32_t t = 0; t < BYTE_TRIES; t++) {
			uint32_t lsr = rd32(io, BTIF_PHYS + BTIF_LSR);

			if (lsr & (LSR_THRE | LSR_TEMT)) {
				ready = true;
				break;
			}
			io->delay_us(io->context, BTIF_POLL_US);
		}
		if (!ready) {
			*sent = at;
			return false;
		}
		io->write8(io->context, BTIF_PHYS + BTIF_THR_RBR, bytes[at++]);
	}
	*sent = at;
	return true;
}

static bool
btif_read_byte_tries(const struct mtk6785_wmt_io *io, uint8_t *byte, uint32_t tries)
{
	for (uint32_t t = 0; t < tries; t++) {
		if (rd32(io, BTIF_PHYS + BTIF_LSR) & LSR_DR) {
			*byte = io->read8(io->context, BTIF_PHYS + BTIF_THR_RBR);
			return true;
		}
		io->delay_us(io->context, BTIF_POLL_US);
	}
	return false;
}

static bool
btif_read_byte(const struct mtk6785_wmt_io *io, uint8_t *byte)
{
	return btif_read_byte_tries(io, byte, BYTE_TRIES);
}

/* Discard whatever the MCU already sent; vendor flushes the STP RX queue before
 * every TX (wmt_ctrl_tx_ex). Returns the count, first 4 bytes packed LE. */
static uint32_t
btif_rx_drain(const struct mtk6785_wmt_io *io, uint32_t *head)
{
	uint32_t count = 0;

	*head = 0;
	while (rd32(io, BTIF_PHYS + BTIF_LSR) & LSR_DR) {
		uint8_t byte = io->read8(io->context, BTIF_PHYS + BTIF_THR_RBR);

		if (count < 4) {
			*head |= (uint32_t)byte << (8 * count);
		}
		if (++count >= 4096) {
			break;
		}
	}
	return count;
}

/* Stays in MTKSTP_SYNC until 0x80 (stp_parser_data_in_mand_mode), discarding junk. */
static enum mtk6785_wmt_status
btif_read_frame(const struct mtk6785_wmt_io *io, uint8_t *type, uint8_t *payload, uint32_t room,
    uint32_t *length)
{
	uint8_t byte = 0;

	for (uint32_t junk = 0; junk < 64; junk++) {
		if (!btif_read_byte_tries(io, &byte, FRAME_TRIES)) {
			return MTK6785_WMT_TIMEOUT;
		}
		if (byte == 0x80) {
			break;
		}
		if (junk == 63) {
			return MTK6785_WMT_PROTOCOL;
		}
	}
	if (!btif_read_byte(io, &byte)) {
		return MTK6785_WMT_TIMEOUT;
	}
	*type = (uint8_t)((byte >> 4) & 0x7u);
	*length = (uint32_t)(byte & 0x0fu) << 8;
	if (*type > 7u) {
		return MTK6785_WMT_PROTOCOL;
	}
	if (!btif_read_byte(io, &byte)) {
		return MTK6785_WMT_TIMEOUT;
	}
	*length |= byte;
	if (*length >= room) {
		return MTK6785_WMT_PROTOCOL;
	}
	if (!btif_read_byte(io, &byte)) { /* checksum byte: ignored in MAND mode */
		return MTK6785_WMT_TIMEOUT;
	}
	for (uint32_t i = 0; i < *length; i++) {
		if (!btif_read_byte(io, &payload[i])) {
			return MTK6785_WMT_TIMEOUT;
		}
	}
	uint8_t crc[2];

	for (unsigned i = 0; i < 2; i++) {
		if (!btif_read_byte(io, &crc[i])) {
			return MTK6785_WMT_TIMEOUT;
		}
	}
	if (crc[0] != 0 || crc[1] != 0) { /* vendor only warns; a nonzero CRC means we lost sync */
		return MTK6785_WMT_PROTOCOL;
	}
	return MTK6785_WMT_OK;
}

uint32_t
mtk6785_wmt_mand_frame(uint8_t type, const uint8_t *payload, uint32_t length, uint8_t *out,
    uint32_t out_size)
{
	if (out_size < length + 6) {
		return 0;
	}
	out[0] = 0x80;
	out[1] = (uint8_t)(((type & 0x7u) << 4) | ((length >> 8) & 0x0fu));
	out[2] = (uint8_t)length;
	out[3] = 0x00;
	for (uint32_t i = 0; i < length; i++) {
		out[4 + i] = payload[i];
	}
	out[4 + length] = 0x00;
	out[5 + length] = 0x00;
	return length + 6;
}

uint16_t
mtk6785_wmt_crc16(const uint8_t *bytes, uint32_t length)
{
	/* CRC-16/ARC, the table in osal.c is the reflected 0x8005 polynomial. */
	uint16_t crc = 0;

	for (uint32_t i = 0; i < length; i++) {
		crc ^= bytes[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0xa001u) : (uint16_t)(crc >> 1);
		}
	}
	return crc;
}

uint32_t
mtk6785_wmt_full_frame(const struct mtk6785_wmt_stp_state *state, uint8_t type,
    const uint8_t *payload, uint32_t length, uint8_t *out, uint32_t out_size)
{
	uint16_t crc;

	if (!state || !out || length > 0xfffu || out_size < length + 6) {
		return 0;
	}
	out[0] = (uint8_t)(0x80u | ((state->txseq & 7u) << 3) | (state->txack & 7u));
	out[1] = (uint8_t)(((type & 7u) << 4) | ((length >> 8) & 0x0fu));
	out[2] = (uint8_t)length;
	out[3] = (uint8_t)(out[0] + out[1] + out[2]);
	for (uint32_t i = 0; i < length; i++) {
		out[4 + i] = payload[i];
	}
	crc = mtk6785_wmt_crc16(payload, length);
	out[4 + length] = (uint8_t)crc;
	out[5 + length] = (uint8_t)(crc >> 8);
	return length + 6;
}

bool
mtk6785_wmt_patch_parse(const uint8_t *file, uint32_t size, uint32_t *address, uint32_t *body_length)
{
	/* WMT_PATCH (28 B) + OPT_PATCH_CHECKSUM 2 B (wmt_ic_soc.c mtk_wcn_soc_patch_dwn()). */
	if (!file || size <= 30) {
		return false;
	}
	if (address) {
		*address = (uint32_t)file[24] | ((uint32_t)file[25] << 8) | ((uint32_t)file[26] << 16) |
		    ((uint32_t)file[27] << 24);
	}
	if (body_length) {
		*body_length = size - 30;
	}
	return true;
}

/* hal_btif_hw_init (btif_plat.c:501) with the vendor's threshold defaults. */
static void
btif_hw_init(const struct mtk6785_wmt_io *io)
{
	uint64_t fifo = BTIF_PHYS + BTIF_FIFOCTRL;
	uint64_t dma = BTIF_PHYS + BTIF_DMA_EN;
	uint64_t ier = BTIF_PHYS + BTIF_IER;

	wr32(io, BTIF_PHYS + BTIF_FAKELCR, 0); /* normal mode */
	wr32(io, BTIF_PHYS + BTIF_HANDSHAKE, rd32(io, BTIF_PHYS + BTIF_HANDSHAKE) | 1u);
	wr32(io, fifo, rd32(io, fifo) | FIFO_CLR_RX);
	wr32(io, fifo, rd32(io, fifo) & ~FIFO_CLR_RX);
	wr32(io, fifo, rd32(io, fifo) | FIFO_CLR_TX);
	wr32(io, fifo, rd32(io, fifo) & ~FIFO_CLR_TX);
	wr32(io, BTIF_PHYS + BTIF_TRI_LVL, TRI_LVL_TX8_RX1);
	wr32(io, dma, (rd32(io, dma) & ~(DMA_EN_RX | DMA_EN_TX)) | DMA_EN_AUTORST);
	wr32(io, ier, (rd32(io, ier) & ~IER_TXEEN) | IER_RXFEN);
}

static bool
bytes_eq(const uint8_t *a, const uint8_t *b, uint32_t length)
{
	for (uint32_t i = 0; i < length; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static enum mtk6785_wmt_status
wmt_command(const struct mtk6785_wmt_io *io, const uint8_t *cmd, uint32_t cmd_len,
    const uint8_t *want_evt, uint32_t want_len, uint8_t *evt, uint32_t evt_room,
    uint32_t *evt_len, uint32_t *tx_bytes)
{
	uint8_t frame[4 + 64 + 2];
	uint8_t type = 0;
	uint32_t frame_len = mtk6785_wmt_mand_frame(WMT_TASK, cmd, cmd_len, frame, sizeof(frame));
	uint32_t sent = 0;
	enum mtk6785_wmt_status status;

	if (frame_len == 0) {
		return MTK6785_WMT_PROTOCOL;
	}
	{
		uint32_t head = 0;
		uint32_t flushed = btif_rx_drain(io, &head);

		if (flushed) {
			say(io, "wmt: rx flushed", flushed, head);
		}
	}
	btif_wake(io);
	if (!btif_write(io, frame, frame_len, &sent)) {
		*tx_bytes += sent;
		return MTK6785_WMT_TIMEOUT;
	}
	*tx_bytes += sent;
	status = btif_read_frame(io, &type, evt, evt_room, evt_len);
	if (status != MTK6785_WMT_OK) {
		return status;
	}
	if (type != WMT_TASK) {
		return MTK6785_WMT_PROTOCOL;
	}
	if (want_evt && (*evt_len < want_len || !bytes_eq(evt, want_evt, want_len))) {
		return MTK6785_WMT_EVENT;
	}
	return MTK6785_WMT_OK;
}

/* stp_send_ack (stp_core.c:1107): 4 bytes, no CRC when the length is 0. */
static bool
stp_send_ack(const struct mtk6785_wmt_io *io, uint8_t ack, uint32_t *tx_bytes)
{
	uint8_t frame[4];
	uint32_t sent = 0;

	frame[0] = (uint8_t)(0x80u | (ack & 7u)); /* seq 0 for an ACK-only frame */
	frame[1] = 0x00;
	frame[2] = 0x00;
	frame[3] = (uint8_t)(frame[0] + frame[1] + frame[2]);
	if (!btif_write(io, frame, sizeof(frame), &sent)) {
		*tx_bytes += sent;
		return false;
	}
	*tx_bytes += sent;
	return true;
}

/* stp_parser_data_in_full_mode (stp_core.c:1690): 0x80|seq<<3|ack, type<<4|len>>8,
 * len, sum, payload, CRC16 LE. length 0 = ACK-only, exactly 4 bytes and no CRC. */
static enum mtk6785_wmt_status
stp_read_frame(const struct mtk6785_wmt_io *io, struct mtk6785_wmt_stp_state *state,
    uint8_t *type, uint8_t *payload, uint32_t room, uint32_t *length)
{
	uint8_t b0 = 0, b1, b2, sum;
	uint32_t len, seq;

	for (uint32_t junk = 0; junk < 64; junk++) {
		if (!btif_read_byte_tries(io, &b0, FRAME_TRIES)) {
			return MTK6785_WMT_TIMEOUT;
		}
		if (b0 & 0x80u) {
			break;
		}
		if (junk == 63) {
			return MTK6785_WMT_PROTOCOL;
		}
	}
	if (!btif_read_byte(io, &b1) || !btif_read_byte(io, &b2) || !btif_read_byte(io, &sum)) {
		return MTK6785_WMT_TIMEOUT;
	}
	if (sum != (uint8_t)(b0 + b1 + b2)) {
		return MTK6785_WMT_PROTOCOL;
	}
	*type = (uint8_t)((b1 >> 4) & 0x7u);
	len = ((uint32_t)(b1 & 0x0fu) << 8) | b2;
	if (len == 0) { /* ACK-only: b0 bits 0..2 acknowledge our TX seq */
		*length = 0;
		return MTK6785_WMT_OK;
	}
	if (len >= room) {
		return MTK6785_WMT_PROTOCOL;
	}
	for (uint32_t i = 0; i < len; i++) {
		if (!btif_read_byte(io, &payload[i])) {
			return MTK6785_WMT_TIMEOUT;
		}
	}
	{
		uint8_t crc[2];
		uint16_t want;

		if (!btif_read_byte(io, &crc[0]) || !btif_read_byte(io, &crc[1])) {
			return MTK6785_WMT_TIMEOUT;
		}
		want = mtk6785_wmt_crc16(payload, len);
		if (crc[0] != (uint8_t)want || crc[1] != (uint8_t)(want >> 8)) {
			return MTK6785_WMT_PROTOCOL;
		}
	}
	seq = (b0 >> 3) & 7u;
	if (seq != state->expected) {
		return MTK6785_WMT_PROTOCOL;
	}
	state->txack = (uint8_t)seq;
	state->expected = (uint8_t)((seq + 1u) & 7u);
	*length = len;
	return MTK6785_WMT_OK;
}

/* Read frames until a WMT data frame arrives; ACK-only frames are consumed and
 * every accepted data frame is acknowledged (stp_process_rxack/stp_send_ack). */
static enum mtk6785_wmt_status
stp_read_until_data(const struct mtk6785_wmt_io *io, struct mtk6785_wmt_stp_state *state,
    uint8_t *payload, uint32_t room, uint32_t *length, uint32_t *tx_bytes)
{
	for (uint32_t frames = 0; frames < 8; frames++) {
		uint8_t type = 0;
		enum mtk6785_wmt_status status = stp_read_frame(io, state, &type, payload, room, length);

		if (status != MTK6785_WMT_OK) {
			return status;
		}
		if (*length == 0) {
			continue;
		}
		if (type != WMT_TASK) {
			return MTK6785_WMT_PROTOCOL;
		}
		if (!stp_send_ack(io, state->txack, tx_bytes)) {
			return MTK6785_WMT_TIMEOUT;
		}
		return MTK6785_WMT_OK;
	}
	return MTK6785_WMT_TIMEOUT;
}

/* wmt_command() with full-mode framing; the caller owns the sequence state. */
static enum mtk6785_wmt_status
wmt_command_full(const struct mtk6785_wmt_io *io, struct mtk6785_wmt_stp_state *state,
    const uint8_t *cmd, uint32_t cmd_len, const uint8_t *want_evt, uint32_t want_len,
    uint8_t *evt, uint32_t evt_room, uint32_t *evt_len, uint32_t *tx_bytes)
{
	uint8_t frame[4 + 64 + 2];
	uint32_t frame_len = mtk6785_wmt_full_frame(state, WMT_TASK, cmd, cmd_len, frame, sizeof(frame));
	uint32_t sent = 0;
	enum mtk6785_wmt_status status;
	uint32_t head = 0;
	uint32_t flushed = btif_rx_drain(io, &head);

	if (flushed) {
		say(io, "wmt: stp rx flushed", flushed, head);
	}
	if (frame_len == 0) {
		return MTK6785_WMT_PROTOCOL;
	}
	btif_wake(io);
	if (!btif_write(io, frame, frame_len, &sent)) {
		*tx_bytes += sent;
		return MTK6785_WMT_TIMEOUT;
	}
	*tx_bytes += sent;
	state->txseq = (uint8_t)((state->txseq + 1u) & 7u);
	status = stp_read_until_data(io, state, evt, evt_room, evt_len, tx_bytes);
	if (status != MTK6785_WMT_OK) {
		return status;
	}
	if (want_evt && (*evt_len < want_len || !bytes_eq(evt, want_evt, want_len))) {
		return MTK6785_WMT_EVENT;
	}
	return MTK6785_WMT_OK;
}

enum mtk6785_wmt_status
mtk6785_wmt_run(const struct mtk6785_wmt_io *io, const uint8_t *patch_file, uint32_t patch_size,
    struct mtk6785_wmt_report *report)
{
	struct mtk6785_wmt_report none = { 0 };
	uint32_t addr = 0, body = 0;
	uint32_t sta_before, evt_len = 0;
	uint8_t evt[64];
	enum mtk6785_wmt_status status = MTK6785_WMT_OK;
	bool was_gated;

	if (!report) {
		report = &none;
	}
	*report = none;
	report->stp_status = 0xffffffffu; /* stage E1 not reached */
	if (!mtk6785_wmt_patch_parse(patch_file, patch_size, &addr, &body)) {
		return MTK6785_WMT_PATCH;
	}
	report->patch_addr = addr;
	report->patch_body = body;

	sta_before = rd32(io, INFRA_PHYS + INFRA0_CG_STA);
	was_gated = (sta_before & BTIF_CG_BIT) != 0;
	wr32(io, INFRA_PHYS + INFRA0_CG_CLR, BTIF_CG_BIT); /* ungate */
	io->delay_us(io->context, 10);
	report->gate_sta = rd32(io, INFRA_PHYS + INFRA0_CG_STA);
	say(io, "wmt: gate sta", report->gate_sta, sta_before);
	if (report->gate_sta & BTIF_CG_BIT) {
		status = MTK6785_WMT_BTIF;
		goto out;
	}
	btif_hw_init(io);
	report->lsr = rd32(io, BTIF_PHYS + BTIF_LSR);
	say(io, "wmt: btif lsr", report->lsr, rd32(io, BTIF_PHYS + BTIF_TRI_LVL));

	/* PDA config cmd (WMT_PATCH_PDA_CFG_CMD, wmt_ic_soc.c:178), scramble key 0. */
	{
		static const uint8_t want[5] = { 0x02, 0x01, 0x01, 0x00, 0x00 };
		uint8_t cmd[21] = { 0x01, 0x01, 0x11, 0x00, 0x00 };

		/* The patch descriptor's low byte is a flag, not address bits:
		 * wmt_launcher clears addRess[0] before SET_PATCH_INFO, and that is
		 * what makes the chip answer WMT reset after the PDA download. */
		cmd[5] = 0;
		cmd[6] = (uint8_t)(addr >> 8);
		cmd[7] = (uint8_t)(addr >> 16);
		cmd[8] = (uint8_t)(addr >> 24);
		cmd[9] = (uint8_t)body;
		cmd[10] = (uint8_t)(body >> 8);
		cmd[11] = (uint8_t)(body >> 16);
		cmd[12] = (uint8_t)(body >> 24);
		cmd[17] = 0x2f;
		cmd[18] = 0x02;
		cmd[19] = 0x02;
		status = wmt_command(io, cmd, sizeof(cmd), want, sizeof(want), evt, sizeof(evt),
		    &evt_len, &report->tx_bytes);
		say(io, "wmt: pda cfg", (uint32_t)status, evt_len);
		if (status != MTK6785_WMT_OK) {
			goto out;
		}
	}

	/* Raw PDA stream: 12-byte header (total size incl. header), then the body, no STP
	 * framing (mtk_wcn_soc_pda_patch_dwn(), wmt_core_tx bRawFlag=TRUE). */
	{
		uint8_t hdr[12] = { 0 };
		uint32_t total = body + sizeof(hdr);
		uint32_t sent = 0;

		hdr[0] = (uint8_t)total;
		hdr[1] = (uint8_t)(total >> 8);
		hdr[2] = (uint8_t)(total >> 16);
		hdr[3] = (uint8_t)(total >> 24);
		btif_wake(io);
		if (!btif_write(io, hdr, sizeof(hdr), &sent)) {
			report->tx_bytes += sent;
			status = MTK6785_WMT_TIMEOUT;
			goto out;
		}
		report->tx_bytes += sizeof(hdr);
		/* Vendor sends the body in 1000-byte fragments, each its own TX
		 * (mtk_wcn_soc_pda_patch_dwn); drain TX between fragments. */
		for (uint32_t off = 0; off < body; off += PDA_FRAG_SIZE) {
			uint32_t chunk = body - off > PDA_FRAG_SIZE ? PDA_FRAG_SIZE : body - off;

			if (!btif_write(io, patch_file + 30 + off, chunk, &sent)) {
				report->tx_bytes += sent;
				status = MTK6785_WMT_TIMEOUT;
				goto out;
			}
			report->tx_bytes += chunk;
			for (uint32_t t = 0; t < DRAIN_TRIES; t++) {
				if (rd32(io, BTIF_PHYS + BTIF_LSR) & LSR_TEMT) {
					break;
				}
				io->delay_us(io->context, BTIF_POLL_US);
				if (t == DRAIN_TRIES - 1) {
					status = MTK6785_WMT_TIMEOUT;
					goto out;
				}
			}
		}
		say(io, "wmt: pda body sent", body, addr);
		/* Watch RX briefly: bytes here separate "MCU still busy/rejecting"
		 * from "MCU silent". They would be junk for the reset reader. */
		{
			uint32_t head = 0, count = 0;

			for (uint32_t t = 0; t < PDA_RX_TRIES; t++) {
				uint32_t got = btif_rx_drain(io, &head);

				if (got) {
					if (count == 0) {
						report->pda_rx_head = head;
					}
					count += got;
					break;
				}
				io->delay_us(io->context, BTIF_POLL_US);
			}
			report->pda_rx_count = count;
			say(io, "wmt: pda rx", count, report->pda_rx_head);
		}
	}

	/* init_table_3: WMT reset (wmt_ic_soc.c:806). Stage D take 3 proved the MCU
	 * answers WMT reset, SET_CHIP_ID and QUERY_A_DIE in mandatory mode after a
	 * PDA patch, so keep that order here; the vendor's PDA flow switches to
	 * full mode between the reset and SET_CHIP_ID, which is stage E1 below. */
	{
		static const uint8_t cmd[5] = { 0x01, 0x07, 0x01, 0x00, 0x04 };
		static const uint8_t want[5] = { 0x02, 0x07, 0x01, 0x00, 0x00 };

		status = wmt_command(io, cmd, sizeof(cmd), want, sizeof(want), evt, sizeof(evt),
		    &evt_len, &report->tx_bytes);
		say(io, "wmt: reset", (uint32_t)status, evt_len);
		if (status != MTK6785_WMT_OK) {
			uint32_t head = 0;

			say(io, "wmt: reset lsr", rd32(io, BTIF_PHYS + BTIF_LSR),
			    btif_rx_drain(io, &head));
			say(io, "wmt: reset rx head", head, 0);
			goto out;
		}
	}
	{
		/* PLATFORM_SOC_CHIP 0x6785 (platform/include/mt6785.h:41), little-endian. */
		static const uint8_t cmd[9] = { 0x01, 0x02, 0x05, 0x00, 0x11, 0x85, 0x67, 0x00, 0x00 };
		static const uint8_t want[5] = { 0x02, 0x02, 0x01, 0x00, 0x00 };

		status = wmt_command(io, cmd, sizeof(cmd), want, sizeof(want), evt, sizeof(evt),
		    &evt_len, &report->tx_bytes);
		say(io, "wmt: set chip id", (uint32_t)status, evt_len);
		if (status != MTK6785_WMT_OK) {
			goto out;
		}
	}
	{
		static const uint8_t cmd[5] = { 0x01, 0x02, 0x01, 0x00, 0x12 };
		static const uint8_t want[4] = { 0x02, 0x02, 0x05, 0x00 };

		status = wmt_command(io, cmd, sizeof(cmd), want, sizeof(want), evt, sizeof(evt),
		    &evt_len, &report->tx_bytes);
		if (status == MTK6785_WMT_OK && evt_len >= 9) {
			report->adie = (uint32_t)evt[5] | ((uint32_t)evt[6] << 8) |
			    ((uint32_t)evt[7] << 16) | ((uint32_t)evt[8] << 24);
		}
		say(io, "wmt: query a-die", (uint32_t)status, report->adie);
	}

	/* Stage E1: _wmt_soc_mode_ctrl(MTKSTP_BTIF_FULL_MODE) (wmt_ic_soc.c:1136).
	 * Vendor order: QUERY_STP in MAND (default options 0x11) -> SET_STP with the
	 * vendor word 0x01680EDB -> host switches its framing -> 10 ms -> QUERY_STP
	 * again, which must answer with full-mode options 0x01680EDB. The vendor
	 * aborts on any mismatch (osal_assert on init_table_1_2), so every expected
	 * byte is checked here. A failure lands in report->stp_status and does not
	 * change the stage-D return value. */
	if (status == MTK6785_WMT_OK) {
		static const uint8_t query_cmd[5] = { 0x01, 0x04, 0x01, 0x00, 0x04 };
		static const uint8_t query_evt[10] = { 0x02, 0x04, 0x06, 0x00, 0x00, 0x04, 0x11, 0x00, 0x00, 0x00 };
		static const uint8_t set_cmd[9] = { 0x01, 0x04, 0x05, 0x00, 0x03, 0xdb, 0x0e, 0x68, 0x01 };
		static const uint8_t set_evt[6] = { 0x02, 0x04, 0x02, 0x00, 0x00, 0x03 };
		static const uint8_t full_evt[10] = { 0x02, 0x04, 0x06, 0x00, 0x00, 0x04, 0xdb, 0x0e, 0x68, 0x01 };
		struct mtk6785_wmt_stp_state stp = { 0, 7, 0 }; /* stp_rest_ctx_state() */
		enum mtk6785_wmt_status estatus;

		estatus = wmt_command(io, query_cmd, sizeof(query_cmd), query_evt, sizeof(query_evt),
		    evt, sizeof(evt), &evt_len, &report->tx_bytes);
		if (estatus == MTK6785_WMT_OK && evt_len >= sizeof(query_evt)) {
			report->stp_query = (uint32_t)evt[6] | ((uint32_t)evt[7] << 8) |
			    ((uint32_t)evt[8] << 16) | ((uint32_t)evt[9] << 24);
		}
		say(io, "wmt: stp query", (uint32_t)estatus, evt_len);
		if (estatus == MTK6785_WMT_OK) {
			evt_len = 0;
			estatus = wmt_command(io, set_cmd, sizeof(set_cmd), set_evt, sizeof(set_evt),
			    evt, sizeof(evt), &evt_len, &report->tx_bytes);
			say(io, "wmt: stp set", (uint32_t)estatus, evt_len);
		}
		if (estatus == MTK6785_WMT_OK) {
			/* mtk_wcn_stp_enable(1) resets the 3-bit state (stp_core.c:2422
			 * stp_rest_ctx_state) before the host starts full mode; the chip
			 * needs at least 2 ms (wmt_ic_soc.c step 4), vendor sleeps 10 ms. */
			io->delay_us(io->context, 10000);
			evt_len = 0;
			estatus = wmt_command_full(io, &stp, query_cmd, sizeof(query_cmd),
			    full_evt, sizeof(full_evt), evt, sizeof(evt), &evt_len, &report->tx_bytes);
			if (estatus == MTK6785_WMT_OK && evt_len >= sizeof(full_evt)) {
				report->stp_full = (uint32_t)evt[6] | ((uint32_t)evt[7] << 8) |
				    ((uint32_t)evt[8] << 16) | ((uint32_t)evt[9] << 24);
			}
			say(io, "wmt: stp full", (uint32_t)estatus, evt_len);
		}
		report->stp_status = (uint32_t)estatus;
		if (estatus == MTK6785_WMT_OK) {
			report->stp = stp; /* stage E2 continues this conversation */
		}
	}

out:
	if (was_gated) {
		wr32(io, INFRA_PHYS + INFRA0_CG_SET, BTIF_CG_BIT);
	}
	return status;
}

/* Stage E2: one full-mode command, no event wait (FUNC_CTRL's event is only
 * readable after the firmware download that its own probe triggered). */
enum mtk6785_wmt_status
mtk6785_wmt_send_full(const struct mtk6785_wmt_io *io, struct mtk6785_wmt_stp_state *state,
    const uint8_t *cmd, uint32_t cmd_len, uint32_t *tx_bytes)
{
	uint8_t frame[4 + 64 + 2];
	uint32_t frame_len = mtk6785_wmt_full_frame(state, WMT_TASK, cmd, cmd_len, frame, sizeof(frame));
	uint32_t sent = 0;

	if (frame_len == 0) {
		return MTK6785_WMT_PROTOCOL;
	}
	btif_wake(io);
	if (!btif_write(io, frame, frame_len, &sent)) {
		if (tx_bytes) {
			*tx_bytes += sent;
		}
		return MTK6785_WMT_TIMEOUT;
	}
	if (tx_bytes) {
		*tx_bytes += sent;
	}
	state->txseq = (uint8_t)((state->txseq + 1u) & 7u);
	return MTK6785_WMT_OK;
}

enum mtk6785_wmt_status
mtk6785_wmt_read_event_full(const struct mtk6785_wmt_io *io, struct mtk6785_wmt_stp_state *state,
    uint8_t *evt, uint32_t evt_room, uint32_t *evt_len, uint32_t *tx_bytes)
{
	return stp_read_until_data(io, state, evt, evt_room, evt_len, tx_bytes);
}
