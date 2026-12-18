/* Host test: fake BTIF + MCU emulator answering STP-MAND frames (stage D). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hakios.mtk6785_wmt.h"

#define BTIF_PA  0x1100c000ULL
#define INFRA_PA 0x10001000ULL
#define CG_BIT   (1u << 31)

struct fake {
	bool gated;
	uint32_t regs[16];            /* BTIF offsets 0x00..0x3c mirrored by offset/4 */
	uint32_t tri, wak, handshake;
	uint8_t tx[60000];            /* everything written to THR, in order */
	uint32_t tx_len;
	uint8_t rx[256];              /* MCU -> AP queue */
	uint32_t rx_len, rx_pos;
	/* emulator state */
	uint8_t frame[128];
	uint32_t frame_len, frame_pos, frame_payload;
	uint32_t raw_left;
	bool raw;
	uint8_t pda_cfg[21];
	bool saw_cfg, saw_raw_hdr;
	uint8_t raw_hdr[12];
	uint32_t raw_pos;
	bool stall;                   /* never answer: exercises the timeout path */
	bool pda_junk;                /* MCU sends 2 stray bytes after the PDA body */
	bool reset_pending;           /* reset answer held back for reset_left LSR polls */
	uint32_t reset_left;
	bool full;                    /* host switched to STP full-mode framing */
	bool bad_full;                /* host full-mode header/CRC/ack was wrong */
	bool saw_host_ack;            /* host acknowledged our full-mode data frame */
	bool saw_full_query;          /* a full-mode QUERY_STP arrived */
	bool saw_set_stp;             /* SET_STP carried the vendor option word */
	uint8_t emu_seq;              /* seq of the full-mode frame we send */
};

static void
rx_push(struct fake *f, uint8_t b)
{
	f->rx[f->rx_len++] = b;
}

static void
respond(struct fake *f, const uint8_t *payload, uint32_t len)
{
	rx_push(f, 0x80);
	rx_push(f, (uint8_t)((4u << 4) | ((len >> 8) & 0x0fu)));
	rx_push(f, (uint8_t)len);
	rx_push(f, 0x00);
	for (uint32_t i = 0; i < len; i++) {
		rx_push(f, payload[i]);
	}
	rx_push(f, 0x00);
	rx_push(f, 0x00);
}

/* STP full-mode data frame: 0x80|seq<<3|ack, type<<4|len>>8, len, sum, payload, CRC16 LE. */
static void
respond_full(struct fake *f, const uint8_t *payload, uint32_t len, uint8_t ack)
{
	uint16_t crc = mtk6785_wmt_crc16(payload, len);
	uint8_t b0 = (uint8_t)(0x80u | ((f->emu_seq & 7u) << 3) | (ack & 7u));
	uint8_t b1 = (uint8_t)((4u << 4) | ((len >> 8) & 0x0fu));

	rx_push(f, b0);
	rx_push(f, b1);
	rx_push(f, (uint8_t)len);
	rx_push(f, (uint8_t)(b0 + b1 + (uint8_t)len));
	for (uint32_t i = 0; i < len; i++) {
		rx_push(f, payload[i]);
	}
	rx_push(f, (uint8_t)crc);
	rx_push(f, (uint8_t)(crc >> 8));
}

static void
emu_full_done(struct fake *f)
{
	const uint8_t *h = f->frame;
	uint32_t len = f->frame_payload;
	uint8_t seq = (uint8_t)((h[0] >> 3) & 7u);
	uint8_t ack = (uint8_t)(h[0] & 7u);

	f->frame_pos = 0;
	f->frame_payload = 0;
	if (h[3] != (uint8_t)(h[0] + h[1] + h[2])) {
		f->bad_full = true;
	}
	if (len == 0) { /* host ACK: its ack field must name the seq we just sent */
		if (ack != f->emu_seq) {
			f->bad_full = true;
		}
		f->saw_host_ack = true;
		return;
	}
	if (seq != 0) {
		f->bad_full = true;
	}
	if (len == 5 && h[4] == 0x01 && h[5] == 0x04 && h[6] == 0x01) {
		static const uint8_t evt[10] = { 0x02, 0x04, 0x06, 0x00, 0x00, 0x04, 0xdb, 0x0e, 0x68, 0x01 };
		uint16_t crc = mtk6785_wmt_crc16(&h[4], len);
		uint8_t ack0 = (uint8_t)(0x80u | seq);

		if (h[4 + len] != (uint8_t)crc || h[5 + len] != (uint8_t)(crc >> 8)) {
			f->bad_full = true;
		}
		f->saw_full_query = true;
		/* ACK the host frame first, then answer: exercises the ACK skip. */
		rx_push(f, ack0);
		rx_push(f, 0x00);
		rx_push(f, 0x00);
		rx_push(f, ack0);
		respond_full(f, evt, sizeof(evt), seq);
	} else {
		f->bad_full = true;
	}
}

static void
emu_feed_full(struct fake *f, uint8_t b)
{
	if (f->frame_pos == 0 && !(b & 0x80u)) {
		return; /* sync hunt */
	}
	f->frame[f->frame_pos++] = b;
	if (f->frame_pos == 2) {
		f->frame_payload = (uint32_t)(f->frame[1] & 0x0fu) << 8;
	} else if (f->frame_pos == 3) {
		f->frame_payload |= b;
	} else if (f->frame_pos == 4) {
		if (f->frame_payload == 0) {
			emu_full_done(f);
		}
	} else if (f->frame_pos == 4 + f->frame_payload + 2) {
		emu_full_done(f);
	}
}

static void
emu_feed(struct fake *f, uint8_t b)
{
	if (f->raw) {
		if (f->raw_pos < 12) {
			f->raw_hdr[f->raw_pos++] = b;
		}
		if (--f->raw_left == 0) {
			f->raw = false;
			f->saw_raw_hdr = true;
			if (f->pda_junk) {
				rx_push(f, 0xaa);
				rx_push(f, 0xbb);
			}
		}
		return;
	}
	if (f->full) {
		emu_feed_full(f, b);
		return;
	}
	if (f->frame_pos == 0 && b != 0x80) {
		return; /* sync hunt */
	}
	if (f->frame_pos < sizeof(f->frame)) {
		f->frame[f->frame_pos] = b;
	}
	f->frame_pos++;
	if (f->frame_pos == 2) {
		f->frame_payload = ((f->frame[1] & 0x0fu) << 8);
	} else if (f->frame_pos == 3) {
		f->frame_payload |= b;
	} else if (f->frame_pos == 4 + f->frame_payload + 2 && f->frame_payload > 0) {
		const uint8_t *p = &f->frame[4];
		uint32_t n = f->frame_payload;

		f->frame_len = f->frame_pos;
		f->frame_pos = 0;
		f->frame_payload = 0;
		if (f->stall) {
			return;
		}
		if (n == 21 && p[0] == 0x01 && p[1] == 0x01 && p[2] == 0x11) {
			static const uint8_t evt[5] = { 0x02, 0x01, 0x01, 0x00, 0x00 };
			uint32_t body = (uint32_t)p[9] | ((uint32_t)p[10] << 8) |
			    ((uint32_t)p[11] << 16) | ((uint32_t)p[12] << 24);

			memcpy(f->pda_cfg, p, 21);
			f->saw_cfg = true;
			respond(f, evt, sizeof(evt));
			f->raw = true;
			f->raw_left = body + 12;
			f->raw_pos = 0;
		} else if (n == 5 && p[0] == 0x01 && p[1] == 0x07) {
			static const uint8_t evt[5] = { 0x02, 0x07, 0x01, 0x00, 0x00 };
			if (f->reset_left) {
				f->reset_pending = true;
			} else {
				respond(f, evt, sizeof(evt));
			}
		} else if (n == 9 && p[0] == 0x01 && p[1] == 0x02 && p[4] == 0x11) {
			static const uint8_t evt[5] = { 0x02, 0x02, 0x01, 0x00, 0x00 };
			respond(f, evt, sizeof(evt));
		} else if (n == 5 && p[0] == 0x01 && p[1] == 0x02 && p[4] == 0x12) {
			static const uint8_t evt[9] = { 0x02, 0x02, 0x05, 0x00, 0x00, 0x31, 0x66, 0x00, 0x00 };
			respond(f, evt, sizeof(evt));
		} else if (n == 5 && p[0] == 0x01 && p[1] == 0x04 && p[4] == 0x04) {
			/* QUERY_STP in MAND: vendor default options 0x11. */
			static const uint8_t evt[10] = { 0x02, 0x04, 0x06, 0x00, 0x00, 0x04, 0x11, 0x00, 0x00, 0x00 };
			respond(f, evt, sizeof(evt));
		} else if (n == 9 && p[0] == 0x01 && p[1] == 0x04 && p[4] == 0x03) {
			/* SET_STP must carry the vendor's hardcoded option word. */
			static const uint8_t evt[6] = { 0x02, 0x04, 0x02, 0x00, 0x00, 0x03 };
			if (p[5] != 0xdb || p[6] != 0x0e || p[7] != 0x68 || p[8] != 0x01) {
				f->bad_full = true;
			}
			f->saw_set_stp = true;
			respond(f, evt, sizeof(evt));
			f->full = true; /* the host switches framing after this event */
		}
	}
}

static uint32_t
f_read32(void *ctx, uint64_t pa)
{
	struct fake *f = ctx;

	if (pa >= INFRA_PA && pa < INFRA_PA + 0x1000) {
		if ((pa & 0xfff) == 0x90) {
			return f->gated ? CG_BIT : 0;
		}
		return 0;
	}
	if (pa >= BTIF_PA && pa < BTIF_PA + 0x1000) {
		switch (pa & 0xfff) {
		case 0x14: /* LSR: DR when queued, THRE|TEMT always */
			if (f->reset_pending && --f->reset_left == 0) {
				static const uint8_t evt[5] = { 0x02, 0x07, 0x01, 0x00, 0x00 };

				f->reset_pending = false;
				respond(f, evt, sizeof(evt));
			}
			return (f->rx_pos < f->rx_len ? 1u : 0) | (1u << 5) | (1u << 6);
		case 0x60:
			return f->tri;
		case 0x64:
			return f->wak;
		case 0x6c:
			return f->handshake;
		default:
			return f->regs[((pa & 0xfff) / 4) % 16];
		}
	}
	return 0xffffffffu;
}

static void
f_write32(void *ctx, uint64_t pa, uint32_t value)
{
	struct fake *f = ctx;

	if (pa >= INFRA_PA && pa < INFRA_PA + 0x1000) {
		if ((pa & 0xfff) == 0x84 && (value & CG_BIT)) {
			f->gated = false;
		}
		if ((pa & 0xfff) == 0x80 && (value & CG_BIT)) {
			f->gated = true;
		}
		return;
	}
	if (pa >= BTIF_PA && pa < BTIF_PA + 0x1000) {
		switch (pa & 0xfff) {
		case 0x60:
			f->tri = value;
			break;
		case 0x64:
			f->wak = value;
			break;
		case 0x6c:
			f->handshake = value;
			break;
		default:
			f->regs[((pa & 0xfff) / 4) % 16] = value;
			break;
		}
	}
}

static uint8_t
f_read8(void *ctx, uint64_t pa)
{
	struct fake *f = ctx;

	(void)pa;
	if (f->rx_pos < f->rx_len) {
		return f->rx[f->rx_pos++];
	}
	return 0xff;
}

static void
f_write8(void *ctx, uint64_t pa, uint8_t value)
{
	struct fake *f = ctx;

	(void)pa;
	if (f->tx_len < sizeof(f->tx)) {
		f->tx[f->tx_len++] = value;
	}
	emu_feed(f, value);
}

static void
f_delay(void *ctx, unsigned us)
{
	(void)ctx;
	(void)us;
}

static void
f_log(void *ctx, const char *what, uint32_t a, uint32_t b)
{
	(void)ctx;
	printf("  [log] %s %#x %#x\n", what, a, b);
}

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int
main(void)
{
	/* mand_frame shape + undersized out buffer */
	{
		uint8_t out[16];
		const uint8_t pl[3] = { 1, 2, 3 };
		uint32_t n = mtk6785_wmt_mand_frame(4, pl, 3, out, sizeof(out));

		CHECK(n == 9);
		CHECK(out[0] == 0x80 && out[1] == 0x40 && out[2] == 3 && out[3] == 0);
		CHECK(out[4] == 1 && out[5] == 2 && out[6] == 3 && out[7] == 0 && out[8] == 0);
		CHECK(mtk6785_wmt_mand_frame(4, pl, 3, out, 8) == 0);
	}
	/* CRC-16/ARC vector + full-mode frame shape */
	{
		uint8_t out[16];
		struct mtk6785_wmt_stp_state st = { 0, 7, 0 };
		const uint8_t pl[1] = { 0xaa };
		uint16_t crc = mtk6785_wmt_crc16(pl, 1);
		uint32_t n;

		CHECK(mtk6785_wmt_crc16((const uint8_t *)"123456789", 9) == 0xbb3du);
		n = mtk6785_wmt_full_frame(&st, 4, pl, 1, out, sizeof(out));
		CHECK(n == 7);
		CHECK(out[0] == 0x87); /* 0x80 | seq 0 << 3 | ack 7 */
		CHECK(out[1] == 0x40 && out[2] == 1);
		CHECK(out[3] == (uint8_t)(out[0] + out[1] + out[2]));
		CHECK(out[4] == 0xaa);
		CHECK(out[5] == (uint8_t)crc && out[6] == (uint8_t)(crc >> 8));
		CHECK(mtk6785_wmt_full_frame(&st, 4, pl, 1, out, 6) == 0);
	}
	/* patch parse: 28-byte header + 2 checksum, addr at offset 24 */
	{
		uint8_t file[64] = { 0 };
		uint32_t addr = 0, body = 0;

		file[24] = 0x11; file[25] = 0xc0; file[26] = 0x01; file[27] = 0x00;
		CHECK(mtk6785_wmt_patch_parse(file, sizeof(file), &addr, &body));
		CHECK(addr == 0x0001c011u);
		CHECK(body == sizeof(file) - 30);
		CHECK(!mtk6785_wmt_patch_parse(file, 30, &addr, &body));
		CHECK(!mtk6785_wmt_patch_parse(NULL, 64, &addr, &body));
	}
	/* full run against the emulator */
	{
		struct fake f = { 0 };
		struct mtk6785_wmt_io io = { &f, f_read32, f_write32, f_read8, f_write8, f_delay, f_log };
		struct mtk6785_wmt_report rep;
		uint8_t file[40 + 30] = { 0 };
		enum mtk6785_wmt_status st;

		f.gated = true;
		f.pda_junk = true;
		f.reset_left = 6000; /* > old 500 ms first-byte budget, < vendor 2 s */
		file[24] = 0x11; file[25] = 0xc0; file[26] = 0x01;
		for (uint32_t i = 30; i < sizeof(file); i++) {
			file[i] = (uint8_t)i;
		}
		st = mtk6785_wmt_run(&io, file, sizeof(file), &rep);
		printf("full run: status %d adie %#x tx %u\n", st, rep.adie, rep.tx_bytes);
		CHECK(st == MTK6785_WMT_OK);
		CHECK(rep.pda_rx_count == 2);
		CHECK(rep.pda_rx_head == 0xbbaau);
		CHECK(rep.patch_addr == 0x0001c011u);
		CHECK(rep.patch_body == 40);
		CHECK(rep.adie == 0x6631u);
		CHECK(f.gated); /* gate restored on the way out */
		CHECK(f.saw_cfg);
		CHECK(f.saw_set_stp);
		CHECK(f.saw_full_query);
		CHECK(f.saw_host_ack);
		CHECK(!f.bad_full);
		CHECK(rep.stp_query == 0x11u);
		CHECK(rep.stp_full == 0x01680edbu);
		CHECK(rep.stp_status == MTK6785_WMT_OK);
		CHECK(le32(&f.pda_cfg[5]) == 0x0001c000u); /* low byte is a flag: launcher clears it */
		CHECK(le32(&f.pda_cfg[9]) == 40);
		CHECK(f.pda_cfg[17] == 0x2f && f.pda_cfg[18] == 0x02 && f.pda_cfg[19] == 0x02);
		CHECK(f.saw_raw_hdr);
		CHECK(le32(f.raw_hdr) == 52);
		/* raw stream right after the PDA config frame (27 B): hdr(12) + body(40) verbatim */
		CHECK(f.tx_len > 27 + 52);
		CHECK(le32(&f.tx[27]) == 52);
		CHECK(memcmp(&f.tx[39], file + 30, 40) == 0);
		/* chip-id bytes 0x85 0x67 present in a framed SET_CHIP_ID */
		bool chipid = false;

		for (uint32_t i = 0; i + 1 < f.tx_len; i++) {
			if (f.tx[i] == 0x85 && f.tx[i + 1] == 0x67) {
				chipid = true;
			}
		}
		CHECK(chipid);
		CHECK(f.tri == 0x18u);
		CHECK(f.handshake & 1u);
	}
	/* short patch rejected before any bus access */
	{
		struct fake f = { 0 };
		struct mtk6785_wmt_io io = { &f, f_read32, f_write32, f_read8, f_write8, f_delay, f_log };
		struct mtk6785_wmt_report rep;
		uint8_t file[30] = { 0 };

		CHECK(mtk6785_wmt_run(&io, file, sizeof(file), &rep) == MTK6785_WMT_PATCH);
		CHECK(f.tx_len == 0);
	}
	/* stalled MCU: bounded timeout, gate still restored */
	{
		struct fake f = { 0 };
		struct mtk6785_wmt_io io = { &f, f_read32, f_write32, f_read8, f_write8, f_delay, f_log };
		struct mtk6785_wmt_report rep;
		uint8_t file[64] = { 0 };
		enum mtk6785_wmt_status st;

		f.gated = true;
		f.stall = true;
		st = mtk6785_wmt_run(&io, file, sizeof(file), &rep);
		printf("stall run: status %d (want TIMEOUT=%d)\n", st, MTK6785_WMT_TIMEOUT);
		CHECK(st == MTK6785_WMT_TIMEOUT);
		CHECK(rep.stp_status == 0xffffffffu); /* stage E1 never ran */
		CHECK(f.gated);
	}
	if (failures) {
		printf("wmt_test: %d FAILURES\n", failures);
		return 1;
	}
	printf("wmt_test: ok\n");
	return 0;
}
