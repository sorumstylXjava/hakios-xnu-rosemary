/* Hardware-independent run-state policy shared by the MTK loader and its host tests. */
#ifndef MTK_RUN_STATE_H
#define MTK_RUN_STATE_H

#include <stdbool.h>
#include <stdint.h>

#define MARK_RUNNING_LEGACY 0x4e52584eu /* "NXRN" */
#define MARK_DONE_LEGACY    0x4e44584eu /* "NXDN" */

static inline uint32_t loader_marker(uint32_t image_epoch, bool done)
{
	if (!image_epoch) {
		return done ? MARK_DONE_LEGACY : MARK_RUNNING_LEGACY;
	}
	/* Same three words, disjoint from the legacy signatures. Use a new epoch for each image. */
	return 0x80000000u | ((image_epoch & 0x3fffffffu) << 1) | (uint32_t)done;
}

enum loader_marker_action { LOADER_START, LOADER_CHAIN, LOADER_RESCUE };

static inline enum loader_marker_action loader_marker_action(uint32_t mark, uint32_t image_epoch, bool via_watcher)
{
	if (mark == loader_marker(image_epoch, true)) {
		return LOADER_CHAIN;
	}
	if (mark == loader_marker(image_epoch, false)) {
		/* A previous jump is not proof its kernel or page tables still occupy DRAM. */
		return image_epoch || via_watcher ? LOADER_CHAIN : LOADER_RESCUE;
	}
	return LOADER_START;
}

enum loader_watch_action { WATCH_SAMPLE, WATCH_TIMEOUT, WATCH_RETURN, WATCH_PARK };

static inline enum loader_watch_action loader_watch_action(bool returned, bool expired, bool via_watcher)
{
	if (returned) {
		return via_watcher ? WATCH_RETURN : WATCH_PARK;
	}
	return expired ? WATCH_TIMEOUT : WATCH_SAMPLE;
}

static inline bool loader_return_log_valid(uint64_t base, uint64_t size, uint64_t pa, uint64_t len)
{
	return len && len <= 4 * 1024 * 1024 && pa >= base && pa - base < size && len <= size - (pa - base);
}

#endif
