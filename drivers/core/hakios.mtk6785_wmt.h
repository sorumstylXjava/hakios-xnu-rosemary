#ifndef _HAKIOS_MTK6785_WMT_H_
#define _HAKIOS_MTK6785_WMT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Stage D: talk to the CONNSYS MCU over BTIF (mt6785.dts btif@1100c000) in STP
 * mandatory mode, download soc1_0_patch_mcu_* with PDA, then WMT reset,
 * SET_CHIP_ID and QUERY_A_DIE (wmt_ic_soc.c, mtk_wcn_soc_sw_init()).
 * All register access goes through this IO table, like hakios.mtk6785_connsys_power.h,
 * so the sequence is host-tested against a fake BTIF.
 */
struct mtk6785_wmt_io {
	void *context;
	uint32_t (*read32)(void *context, uint64_t pa);
	void (*write32)(void *context, uint64_t pa, uint32_t value);
	uint8_t (*read8)(void *context, uint64_t pa);
	void (*write8)(void *context, uint64_t pa, uint8_t value);
	void (*delay_us)(void *context, unsigned us);
	void (*log)(void *context, const char *what, uint32_t a, uint32_t b);
};

enum mtk6785_wmt_status {
	MTK6785_WMT_OK,
	MTK6785_WMT_BTIF,    /* clock gate did not come up */
	MTK6785_WMT_TIMEOUT, /* no byte/frame in time, or TX never drained */
	MTK6785_WMT_PROTOCOL,/* bad STP header, type, length or CRC */
	MTK6785_WMT_EVENT,   /* event payload differs from the vendor's expected event */
	MTK6785_WMT_PATCH,   /* patch file shorter than its 28+2 byte header */
};

/* STP full-mode sequence state (stp_core.c sequence struct), 3-bit seq/ack. */
struct mtk6785_wmt_stp_state {
	uint8_t txseq;     /* next seq to send */
	uint8_t txack;     /* last seq the MCU sent us; echoed as the ack field */
	uint8_t expected;  /* next seq we expect from the MCU */
};

struct mtk6785_wmt_report {
	uint32_t patch_addr;  /* u4PatchVer at file offset 24, the PDA target (wmt_launcher) */
	uint32_t patch_body;  /* file size minus 28-byte WMT_PATCH minus 2-byte checksum */
	uint32_t adie;        /* QUERY_A_DIE payload bytes 5..8, 0 when the event is short */
	uint32_t tx_bytes;    /* raw+framed bytes written to THR */
	uint32_t gate_sta;    /* INFRACFG_AO STA (0x90) after the gate write */
	uint32_t lsr;         /* BTIF LSR after hw init */
	uint32_t pda_rx_count;/* bytes the MCU sent within 300 ms after the PDA body */
	uint32_t pda_rx_head; /* first 4 of those bytes, little-endian */
	/* Stage E1: STP full-mode switch (_wmt_soc_mode_ctrl(MTKSTP_BTIF_FULL_MODE)). */
	uint32_t stp_query;   /* options the MCU reported in mandatory mode (query STP) */
	uint32_t stp_full;    /* options the MCU reported after the switch (query STP) */
	struct mtk6785_wmt_stp_state stp; /* full-mode state after a successful E1 switch (stage E2) */
	uint32_t stp_status;  /* enum mtk6785_wmt_status of the full-mode sequence only;
	                       * 0xffffffff = stage E1 not reached (stage D failed first) */
};

/* One STP full-mode frame: 0x80|seq<<3|ack, type<<4|len>>8, len, sum, payload,
 * CRC16-ARC little-endian (stp_core.c _mtk_wcn_stp_send_data() full-mode branch). */
uint32_t mtk6785_wmt_full_frame(const struct mtk6785_wmt_stp_state *state, uint8_t type,
    const uint8_t *payload, uint32_t length, uint8_t *out, uint32_t out_size);

/* CRC-16/ARC used by the full-mode frames (osal.c crc16_table, poly 0x8005 reflected). */
uint16_t mtk6785_wmt_crc16(const uint8_t *bytes, uint32_t length);

/*
 * PDA patch layout (platform/mt6785.c sets OPT_PATCH_CHECKSUM and pda_dl_patch_flag=1):
 * WMT_PATCH (28 B, wmt_core.h:433) + 2 checksum bytes (BCNT_PATCH_BUF_CHECKSUM) + body.
 * The PDA target address is the u4PatchVer field at offset 24, read by wmt_launcher.
 */
bool mtk6785_wmt_patch_parse(const uint8_t *file, uint32_t size, uint32_t *address, uint32_t *body_length);

/* One STP mandatory-mode frame: 0x80, type<<4|len>>8, len, 0, payload, 0x00 0x00
 * (stp_core.c _mtk_wcn_stp_send_data(), BTIF MAND branch). Returns the frame size. */
uint32_t mtk6785_wmt_mand_frame(uint8_t type, const uint8_t *payload, uint32_t length,
    uint8_t *out, uint32_t out_size);

/*
 * The whole stage-D sequence. Assumes CONNSYS is already powered with the MCU
 * released and idle (stage B/C); restores the BTIF clock gate on the way out.
 * The return value covers stage D (PDA/reset/chip id/A-die); the stage E1
 * full-mode switch result is in report->stp_status so a failure there cannot
 * hide the stage-D proof.
 */
enum mtk6785_wmt_status mtk6785_wmt_run(const struct mtk6785_wmt_io *io, const uint8_t *patch_file,
    uint32_t patch_size, struct mtk6785_wmt_report *report);

#endif

/* Stage E2 helpers: continue the full-mode STP conversation left by E1.
 * send_full frames one WMT command (btif wake + write, txseq++) without
 * waiting for its event; read_event_full consumes one deferred event. */
enum mtk6785_wmt_status mtk6785_wmt_send_full(const struct mtk6785_wmt_io *io,
    struct mtk6785_wmt_stp_state *state, const uint8_t *cmd, uint32_t cmd_len,
    uint32_t *tx_bytes);
enum mtk6785_wmt_status mtk6785_wmt_read_event_full(const struct mtk6785_wmt_io *io,
    struct mtk6785_wmt_stp_state *state, uint8_t *evt, uint32_t evt_room,
    uint32_t *evt_len, uint32_t *tx_bytes);
