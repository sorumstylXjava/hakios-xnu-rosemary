/* The replay schedule, independent of SpringBoard, Mach and the input device. */
#include <stdlib.h>

#include "touch_replay.h"

#define QUERY_MS       100
#define POLL_MS        50
#define COLD_LAUNCH_MS 15000
#define WARM_LAUNCH_MS 4000
#define CLOSE_MS       5000

static bool
coordinate(const char *text, double *value)
{
	char *end;
	double v = strtod(text, &end);

	if (end == text || *end || !(v > 0 && v < 1)) {
		return false;
	}
	*value = v;
	return true;
}

static bool
number(const char *text, unsigned lo, unsigned hi, unsigned *value)
{
	if (*text == '\0' || text[strspn(text, "0123456789")] != '\0') {
		return false;
	}
	unsigned long v = strtoul(text, NULL, 10);
	if (v < lo || v > hi) {
		return false;
	}
	*value = (unsigned)v;
	return true;
}

bool
touch_replay_parse(struct replay_job *job, const char *x, const char *y, const char *cycles, const char *dwell)
{
	return coordinate(x, &job->x) && coordinate(y, &job->y) && number(cycles, 1, 10, &job->cycles) &&
	       number(dwell, 0, 2000, &job->dwell_ms);
}

static unsigned
shorter(unsigned a, unsigned b)
{
	return a < b ? a : b;
}

static enum replay_screen
wait_for(const struct replay_io *io, void *ctx, enum replay_screen wanted, unsigned timeout)
{
	uint64_t start = io->now_ms(ctx), elapsed = 0;
	enum replay_screen last = REPLAY_NO_REPLY;

	while (elapsed < timeout) {
		last = io->screen(ctx, shorter(QUERY_MS, timeout - (unsigned)elapsed));
		elapsed = io->now_ms(ctx) - start;
		if (elapsed >= timeout) {
			/* A late reply must not authorize input. */
			return last == wanted ? REPLAY_NOT_READY : last;
		}
		if (last == wanted || (wanted == REPLAY_SETTINGS && last == REPLAY_OTHER_APP)) {
			return last;
		}
		io->sleep_ms(ctx, shorter(POLL_MS, timeout - (unsigned)elapsed));
		elapsed = io->now_ms(ctx) - start;
	}
	return last;
}

bool
touch_replay_run(const struct replay_job *job, const struct replay_io *io, void *ctx)
{
	enum replay_screen seen;

	io->report(ctx, "waiting-for-home", 0, REPLAY_NO_REPLY);
	seen = wait_for(io, ctx, REPLAY_HOME, REPLAY_READY_MS);
	if (seen != REPLAY_HOME) {
		io->report(ctx, "home-timeout", 0, seen);
		return false;
	}
	io->report(ctx, "ready", 0, seen);
	for (unsigned cycle = 1; cycle <= job->cycles; cycle++) {
		io->report(ctx, "tap", cycle, seen);
		io->input(ctx, false, job->x, job->y);
		seen = wait_for(io, ctx, REPLAY_SETTINGS, cycle == 1 ? COLD_LAUNCH_MS : WARM_LAUNCH_MS);
		if (seen != REPLAY_SETTINGS) {
			io->report(ctx, seen == REPLAY_OTHER_APP ? "wrong-app" : "app-timeout", cycle, seen);
			return false;
		}
		io->report(ctx, "opened", cycle, seen);
		io->sleep_ms(ctx, job->dwell_ms);
		io->report(ctx, "home", cycle, seen);
		io->input(ctx, true, job->x, job->y);
		seen = wait_for(io, ctx, REPLAY_HOME, CLOSE_MS);
		if (seen != REPLAY_HOME) {
			io->report(ctx, "close-timeout", cycle, seen);
			return false;
		}
		io->report(ctx, "closed", cycle, seen);
		if (cycle < job->cycles) {
			io->sleep_ms(ctx, job->dwell_ms);
		}
	}
	io->report(ctx, "complete", job->cycles, seen);
	return true;
}
