#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "touch_replay.h"

struct test {
	uint64_t ms, query_ms;
	const enum replay_screen *screens;
	unsigned remaining, taps, homes;
	enum replay_screen screen;
	const char *last_event;
};

static uint64_t now(void *ctx)
{
	return ((struct test *)ctx)->ms;
}

static void delay(void *ctx, unsigned ms)
{
	((struct test *)ctx)->ms += ms;
}

static enum replay_screen screen(void *ctx, unsigned budget_ms)
{
	struct test *t = ctx;

	assert(budget_ms > 0 && budget_ms <= 100);
	if (t->query_ms > budget_ms) {
		t->ms += budget_ms;
		return REPLAY_NO_REPLY;
	}
	t->ms += t->query_ms;
	if (t->remaining) {
		t->screen = *t->screens++;
		t->remaining--;
	}
	return t->screen;
}

static void input(void *ctx, bool home, double x, double y)
{
	struct test *t = ctx;

	assert(x == .615 && y == .71);
	if (home) {
		assert(t->screen == REPLAY_SETTINGS && t->taps == t->homes + 1);
		t->homes++;
	} else {
		assert(t->screen == REPLAY_HOME && t->taps == t->homes);
		t->taps++;
	}
}

static void report(void *ctx, const char *event, unsigned cycle, enum replay_screen state)
{
	struct test *t = ctx;

	if (strcmp(event, "opened") == 0) {
		assert(state == REPLAY_SETTINGS && cycle == t->taps);
	}
	if (strcmp(event, "closed") == 0) {
		assert(state == REPLAY_HOME && cycle == t->homes);
	}
	t->last_event = event;
}

static const struct replay_io io = { now, delay, screen, input, report };
static const struct replay_job job = { .615, .71, 2, 250 };

static void test_two_cycles(void)
{
	static const enum replay_screen states[] = {
		REPLAY_NO_REPLY, REPLAY_LOCKED, REPLAY_NOT_READY, REPLAY_HOME,
		REPLAY_HOME, REPLAY_SETTINGS, REPLAY_SETTINGS, REPLAY_HOME,
		REPLAY_SETTINGS, REPLAY_HOME,
	};
	struct test t = { .ms = 4600, .screens = states, .remaining = sizeof(states) / sizeof(states[0]) };

	assert(touch_replay_run(&job, &io, &t));
	assert(t.taps == 2 && t.homes == 2 && t.remaining == 0);
	assert(t.ms >= 4600 + 3 * 250);
	assert(strcmp(t.last_event, "complete") == 0);
}

static void test_no_input_before_home(void)
{
	struct test locked = { .ms = 99, .screen = REPLAY_LOCKED };
	struct test stalled = { .ms = 99, .query_ms = 1000 };

	assert(!touch_replay_run(&job, &io, &locked));
	assert(locked.taps == 0 && locked.homes == 0);
	assert(locked.ms == 99 + REPLAY_READY_MS && strcmp(locked.last_event, "home-timeout") == 0);
	assert(!touch_replay_run(&job, &io, &stalled));
	assert(stalled.taps == 0 && stalled.homes == 0);
	assert(stalled.ms == 99 + REPLAY_READY_MS);
}

static void test_wrong_app_and_no_app(void)
{
	static const enum replay_screen states[] = { REPLAY_HOME, REPLAY_OTHER_APP };
	struct test wrong = { .screens = states, .remaining = 2 }, not_open = { .screen = REPLAY_HOME };

	assert(!touch_replay_run(&job, &io, &wrong));
	assert(wrong.taps == 1 && wrong.homes == 0 && strcmp(wrong.last_event, "wrong-app") == 0);
	assert(!touch_replay_run(&job, &io, &not_open));
	assert(not_open.taps == 1 && not_open.homes == 0 && strcmp(not_open.last_event, "app-timeout") == 0);
}

static void test_no_second_tap_without_home(void)
{
	static const enum replay_screen states[] = { REPLAY_HOME, REPLAY_SETTINGS, REPLAY_LOCKED };
	struct test t = { .screens = states, .remaining = 3 };

	assert(!touch_replay_run(&job, &io, &t));
	assert(t.taps == 1 && t.homes == 1 && strcmp(t.last_event, "close-timeout") == 0);
}

static void test_options(void)
{
	struct replay_job j;

	assert(touch_replay_parse(&j, ".615", ".71", "5", "250"));
	assert(j.x == .615 && j.y == .71 && j.cycles == 5 && j.dwell_ms == 250);
	assert(touch_replay_parse(&j, ".05", ".95", "10", "0"));
	assert(!touch_replay_parse(&j, "NaN", ".71", "5", "250"));
	assert(!touch_replay_parse(&j, ".615", "1", "5", "250"));
	assert(!touch_replay_parse(&j, ".615junk", ".71", "5", "250"));
	assert(!touch_replay_parse(&j, ".615", ".71", "0", "250"));
	assert(!touch_replay_parse(&j, ".615", ".71", "11", "250"));
	assert(!touch_replay_parse(&j, ".615", ".71", "5", "-1"));
	assert(!touch_replay_parse(&j, ".615", ".71", "5", "2001"));
	assert(!touch_replay_parse(&j, ".615", ".71", "9999999999999999999999", "250"));
	assert(!touch_replay_parse(&j, ".615", ".71", "", "250"));
	assert(touch_replay_enabled("touch_replay=1\tdebug=8 touch_lat=1"));
	assert(!touch_replay_enabled("touch_replay=10 touch_lat=1"));
	assert(!touch_replay_enabled("not_touch_replay=1 touch_lat=1"));
	assert(!touch_replay_enabled("touch_replay=1"));
	assert(!touch_replay_enabled(""));
}

int main(void)
{
	test_options();
	test_two_cycles();
	test_no_input_before_home();
	test_wrong_app_and_no_app();
	test_no_second_tap_without_home();
	puts("touch replay: opt-in, bounded readiness, foreground and Home gates passed");
}
