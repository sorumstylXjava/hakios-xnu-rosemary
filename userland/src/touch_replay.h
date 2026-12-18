/* The Settings tap/Home workload and the states SpringBoard can report to it. */
#ifndef TOUCH_REPLAY_H
#define TOUCH_REPLAY_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define REPLAY_SETTINGS_ID "com.apple.Preferences"
#define REPLAY_SOCKET_PATH "/private/var/mobile/tmp/hakios-touch-replay.sock"
#define REPLAY_READY_MS    150000

enum replay_screen {
	REPLAY_NO_REPLY, REPLAY_NOT_READY, REPLAY_LOCKED, REPLAY_HOME, REPLAY_SETTINGS, REPLAY_OTHER_APP,
};

struct replay_job {
	double x, y;
	unsigned cycles, dwell_ms;
};

struct replay_io {
	uint64_t (*now_ms)(void *);
	void (*sleep_ms)(void *, unsigned);
	enum replay_screen (*screen)(void *, unsigned budget_ms);
	void (*input)(void *, bool home, double x, double y);
	void (*report)(void *, const char *event, unsigned cycle, enum replay_screen);
};

static inline bool
touch_replay_enabled(const char *args)
{
	bool replay = false, trace = false;

	while (*(args += strspn(args, " \t"))) {
		size_t len = strcspn(args, " \t");

		replay |= len == sizeof("touch_replay=1") - 1 && memcmp(args, "touch_replay=1", len) == 0;
		trace |= len == sizeof("touch_lat=1") - 1 && memcmp(args, "touch_lat=1", len) == 0;
		args += len;
	}
	return replay && trace;
}

bool touch_replay_parse(struct replay_job *job, const char *x, const char *y, const char *cycles, const char *dwell);
bool touch_replay_run(const struct replay_job *job, const struct replay_io *io, void *ctx);

#endif
