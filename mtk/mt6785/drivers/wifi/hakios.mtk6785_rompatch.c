/*
 * ROM patch download into the CONNSYS EMI window. Header: struct wmt_rom_patch, wmt_core.h:441 of the
 * vendor tree, exactly 48 bytes with no padding (ucDateTime[16], ucPLat[4], u2HwVer, u2SwVer,
 * u4PatchAddr, u4PatchType, u4CRC[4]), little-endian in the file. The vendor only prints hw/sw
 * (byte-swapped) and never compares them, so the fields are reported here, not enforced.
 * Body = file minus the header, copied to EMI + offset (wmt_ic_soc.c:3510,
 * mtk_wcn_soc_rom_patch_dwn(); the loader's cp_rompatch_mcu() did the same and the MCU reached idle).
 */
#include "hakios.mtk6785_rompatch.h"

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t
mtk6785_fnv1a(const uint8_t *data, size_t length)
{
	uint32_t hash = 0x811c9dc5u;

	for (size_t i = 0; i < length; i++) {
		hash = (hash ^ data[i]) * 0x01000193u;
	}
	return hash;
}

enum mtk6785_rompatch_status
mtk6785_rompatch_parse(const uint8_t *file, size_t size, uint32_t offset, uint32_t window,
    struct mtk6785_rompatch_header *header, uint32_t *body_length)
{
	size_t body;

	if (size <= MTK6785_ROMPATCH_HEADER) {
		return MTK6785_ROMPATCH_SHORT;
	}
	body = size - MTK6785_ROMPATCH_HEADER;
	if (offset > window || body > (size_t)(window - offset)) {
		return MTK6785_ROMPATCH_OUT_OF_WINDOW;
	}
	if (header) {
		for (unsigned i = 0; i < 16; i++) {
			header->date[i] = file[i];
		}
		for (unsigned i = 0; i < 4; i++) {
			header->platform[i] = file[16 + i];
			header->crc[i] = le32(file + 32 + 4 * i);
		}
		header->hw = le16(file + 20);
		header->sw = le16(file + 22);
		header->address = le32(file + 24);
		header->type = le32(file + 28);
	}
	if (body_length) {
		*body_length = (uint32_t)body;
	}
	return MTK6785_ROMPATCH_OK;
}

enum mtk6785_rompatch_status
mtk6785_rompatch_install(const struct mtk6785_rompatch_sink *sink, const uint8_t *file, size_t size,
    uint32_t offset, uint32_t window, struct mtk6785_rompatch_header *header, uint32_t *body_length)
{
	uint32_t body;
	uint8_t back[MTK6785_ROMPATCH_VERIFY];
	enum mtk6785_rompatch_status status = mtk6785_rompatch_parse(file, size, offset, window, header, &body);

	if (status != MTK6785_ROMPATCH_OK) {
		return status;
	}
	sink->write(sink->context, offset, file + MTK6785_ROMPATCH_HEADER, body);
	for (uint32_t done = 0; done < body; done += MTK6785_ROMPATCH_VERIFY) {
		uint32_t n = body - done < MTK6785_ROMPATCH_VERIFY ? body - done : MTK6785_ROMPATCH_VERIFY;

		sink->read(sink->context, offset + done, back, n);
		for (uint32_t i = 0; i < n; i++) {
			if (back[i] != file[MTK6785_ROMPATCH_HEADER + done + i]) {
				return MTK6785_ROMPATCH_VERIFY_FAILED;
			}
		}
	}
	if (body_length) {
		*body_length = body;
	}
	return MTK6785_ROMPATCH_OK;
}
