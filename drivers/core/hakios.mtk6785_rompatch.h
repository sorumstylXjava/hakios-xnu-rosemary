#ifndef _HAKIOS_MTK6785_ROMPATCH_H_
#define _HAKIOS_MTK6785_ROMPATCH_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MTK6785_ROMPATCH_HEADER   48
#define MTK6785_ROMPATCH_VERIFY   256

struct mtk6785_rompatch_header {
	uint8_t date[16];
	uint8_t platform[4];
	uint16_t hw, sw;
	uint32_t address, type, crc[4];
};

enum mtk6785_rompatch_status {
	MTK6785_ROMPATCH_OK,
	MTK6785_ROMPATCH_SHORT,
	MTK6785_ROMPATCH_OUT_OF_WINDOW,
	MTK6785_ROMPATCH_VERIFY_FAILED,
};

struct mtk6785_rompatch_sink {
	void *context;
	void (*write)(void *, uint32_t offset, const uint8_t *data, uint32_t length);
	void (*read)(void *, uint32_t offset, uint8_t *data, uint32_t length);
};

/*
 * The loader leaves this table in RAM below the device tree and passes its physical address in
 * consys_fw_pa=. mtkloader.c has the same struct; the ids follow the payload entry names.
 */
#define MTK6785_FW_TABLE_MAGIC 0x31574643u      /* "CFW1" */
#define MTK6785_FW_TABLE_MAX   5

enum mtk6785_fw_id {
	MTK6785_FW_MCU = 1,       /* soc1_0_ram_mcu_2a_1_hdr.bin: 48-byte ROM patch, EMI+0 */
	MTK6785_FW_BT = 2,        /* soc1_0_ram_bt_2a_1_hdr.bin: EMI+0x80000 */
	MTK6785_FW_WIFI = 3,      /* soc1_0_ram_wifi_2a_1_hdr.bin: EMI+0x140000 */
	MTK6785_FW_MCU_PATCH = 4, /* soc1_0_patch_mcu_2a_1_hdr.bin: PDA patch, over BTIF in stage D */
	MTK6785_FW_WLANRAM = 5,   /* WIFI_RAM_CODE_soc1_0_2a_1.bin: WLAN RAM code, stage E2 */
};

struct mtk6785_fw_entry {
	uint32_t id, pa, size, reserved;
};

struct mtk6785_fw_table {
	uint32_t magic, count;
	struct mtk6785_fw_entry entry[MTK6785_FW_TABLE_MAX];
};

enum mtk6785_rompatch_status mtk6785_rompatch_parse(const uint8_t *file, size_t size,
    uint32_t offset, uint32_t window, struct mtk6785_rompatch_header *header, uint32_t *body_length);

enum mtk6785_rompatch_status mtk6785_rompatch_install(const struct mtk6785_rompatch_sink *sink,
    const uint8_t *file, size_t size, uint32_t offset, uint32_t window,
    struct mtk6785_rompatch_header *header, uint32_t *body_length);

uint32_t mtk6785_fnv1a(const uint8_t *data, size_t length);

#endif
