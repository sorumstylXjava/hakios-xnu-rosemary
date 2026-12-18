/* FT3518/focaltech_core.{c,h}: the 63 bytes read from register 0, without the I2C command. */
#include <stdbool.h>
#include <sys/types.h>
#include <sys/hakios.input.h>

#include "hakios.mtk6785.h"

#ifndef KERNEL
/* The host regression tests provide the same event sink as the XNU driver. */
void hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
#endif

#define FTS_FINGERS       10
#define FTS_RECORD_SIZE   6
#define FTS_RECORD_BASE   3
#define FTS_COUNT_OFFSET  2
#define FTS_UP            1
#define FTS_CONTACT       2
#define PANEL_MAX_X       1079  /* rosemary touchscreen.dtsi focaltech,display-coords */
#define PANEL_MAX_Y       2399
#define JITTER_PX         2

static struct point {
	uint16_t x, y;                        /* raw panel position of the last emitted sample */
	bool down;
} last[FTS_FINGERS];

static void
post(uint32_t type, unsigned id)
{
	hakios_touch_post(type, id, last[id].x * 65535u / PANEL_MAX_X,
	    last[id].y * 65535u / PANEL_MAX_Y);
}

unsigned
hakios_mtk6785_touch_release_all(void)
{
	unsigned released = 0;

	for (unsigned id = 0; id < FTS_FINGERS; id++) {
		if (last[id].down) {
			post(HAKIOS_TOUCH_UP, id);
			last[id].down = false;
			released++;
		}
	}
	return released;
}

int
hakios_mtk6785_touch_frame(const uint8_t *data, unsigned length, struct mtk6785_fts_frame_info *info)
{
	struct record {
		uint8_t id, event;
		uint16_t x, y;
	} records[FTS_FINGERS];
	unsigned n = 0, seen = 0, active = 0, points;
	int emitted = 0;

	if (info) {
		*info = (struct mtk6785_fts_frame_info){ 0 };
	}
	if (!data || length != MTK6785_FTS_REPORT_LEN) {
		return MTK6785_FTS_BAD_LENGTH;
	}
	points = data[FTS_COUNT_OFFSET] & 0x0f;
	if (info) {
		info->points = points;
	}
	if (points > FTS_FINGERS) {
		return MTK6785_FTS_BAD_COUNT;
	}
	/* Count active contacts, not records. An UP is legal after the header count, even at count 0. */
	for (; n < FTS_FINGERS; n++) {
		const uint8_t *p = data + FTS_RECORD_BASE + n * FTS_RECORD_SIZE;
		unsigned id = p[2] >> 4, event = p[0] >> 6;

		if (id >= FTS_FINGERS) {
			break;                        /* FTS_MAX_ID: end of the reported records */
		}
		if (event > FTS_CONTACT || (seen & (1u << id))) {
			return MTK6785_FTS_BAD_RECORD;
		}
		seen |= 1u << id;
		active += event != FTS_UP;
		records[n] = (struct record){ id, event, ((p[0] & 0xf) << 8) | p[1], ((p[2] & 0xf) << 8) | p[3] };
	}
	if (!n) {
		return MTK6785_FTS_NO_RECORDS;
	}
	if (info) {
		info->active = active;
	}
	if (active != points) {
		/* Preserve strict parsing for the diagnostic run. FT3518 rejects live records
		 * at count zero, but does not require equality when the count is nonzero. */
		return points == 0 ? MTK6785_FTS_ACTIVE_AT_ZERO : MTK6785_FTS_COUNT_MISMATCH;
	}

	for (unsigned i = 0; i < n; i++) {
		const struct record *r = &records[i];
		struct point *finger = &last[r->id];
		if (r->event == FTS_UP) {
			if (finger->down) {
				post(HAKIOS_TOUCH_UP, r->id);
				finger->down = false;
				if (info) {
					info->up |= 1u << r->id;
				}
				emitted++;
			}
			continue;
		}
		int x = r->x > PANEL_MAX_X ? PANEL_MAX_X : r->x;
		int y = r->y > PANEL_MAX_Y ? PANEL_MAX_Y : r->y;
		int dx = x - finger->x, dy = y - finger->y;
		if (finger->down && dx >= -JITTER_PX && dx <= JITTER_PX && dy >= -JITTER_PX && dy <= JITTER_PX) {
			continue;
		}
		finger->x = x;
		finger->y = y;
		post(finger->down ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN, r->id);
		if (info && !finger->down) {
			info->down |= 1u << r->id;
		}
		finger->down = true;
		emitted++;
	}
	for (unsigned id = 0; id < FTS_FINGERS; id++) {
		if (last[id].down && !(seen & (1u << id))) {
			post(HAKIOS_TOUCH_UP, id);
			last[id].down = false;
			if (info) {
				info->up |= 1u << id;
			}
			emitted++;
		}
	}
	return emitted;
}
