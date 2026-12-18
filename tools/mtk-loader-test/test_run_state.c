#include <assert.h>
#include <stdio.h>

#include "run_state.h"

static void test_markers(void)
{
	const uint32_t old = 1796822198, now = old + 1;
	uint32_t running = loader_marker(now, false), done = loader_marker(now, true);

	assert(loader_marker(0, false) == MARK_RUNNING_LEGACY);
	assert(loader_marker(0, true) == MARK_DONE_LEGACY);
	assert(running != done && running != 0 && done != 0);
	assert(loader_marker_action(MARK_RUNNING_LEGACY, 0, false) == LOADER_RESCUE);
	assert(loader_marker_action(MARK_RUNNING_LEGACY, 0, true) == LOADER_CHAIN);
	assert(loader_marker_action(MARK_DONE_LEGACY, 0, false) == LOADER_CHAIN);
	assert(loader_marker_action(0, now, false) == LOADER_START);
	assert(loader_marker_action(0x123, now, false) == LOADER_START);
	assert(loader_marker_action(MARK_RUNNING_LEGACY, now, false) == LOADER_START);
	assert(loader_marker_action(MARK_DONE_LEGACY, now, true) == LOADER_START);
	assert(loader_marker_action(loader_marker(old, false), now, false) == LOADER_START);
	assert(loader_marker_action(loader_marker(old, true), now, true) == LOADER_START);
	assert(loader_marker_action(running, now, false) == LOADER_CHAIN);
	assert(loader_marker_action(done, now, true) == LOADER_CHAIN);
}

static void test_watcher(void)
{
	assert(loader_watch_action(false, false, false) == WATCH_SAMPLE);
	assert(loader_watch_action(false, true, true) == WATCH_TIMEOUT);
	assert(loader_watch_action(true, false, false) == WATCH_PARK);
	assert(loader_watch_action(true, true, false) == WATCH_PARK);
	assert(loader_watch_action(true, false, true) == WATCH_RETURN);
	assert(loader_watch_action(true, true, true) == WATCH_RETURN);
}

static void test_return_log(void)
{
	const uint64_t base = 0xc0000000, size = 0x3fd00000, max = 4 * 1024 * 1024;

	assert(loader_return_log_valid(base, size, base, max));
	assert(loader_return_log_valid(base, size, base + size - 1, 1));
	assert(!loader_return_log_valid(base, size, base, 0));
	assert(!loader_return_log_valid(base, size, base, max + 1));
	assert(!loader_return_log_valid(base, size, base - 1, 1));
	assert(!loader_return_log_valid(base, size, base + size, 1));
	assert(!loader_return_log_valid(base, size, base + size - 1, 2));
	assert(!loader_return_log_valid(base, size, UINT64_MAX, 2));
	assert(!loader_return_log_valid(base, 0, base, 1));
}

int main(void)
{
	test_markers();
	test_watcher();
	test_return_log();
	puts("mtkloader: marker, watcher and return-log policy passed");
	return 0;
}
