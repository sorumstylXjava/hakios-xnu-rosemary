#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <sys/hakios.input.h>
#include "hakios.mtk6785.h"

static struct hakios_touch events[20];
static unsigned posted;

void
hakios_touch_post(uint32_t type, uint32_t id, uint32_t x, uint32_t y)
{
	assert(posted < sizeof(events) / sizeof(events[0]));
	events[posted++] = (struct hakios_touch){ .type = type, .finger = id, .x = x, .y = y };
}

static void
slot(uint8_t *frame, unsigned i, unsigned event, unsigned id, unsigned x, unsigned y)
{
	uint8_t *p = frame + 3 + 6 * i;

	p[0] = (event << 6) | (x >> 8);
	p[1] = x & 0xff;
	p[2] = (id << 4) | (y >> 8);
	p[3] = y & 0xff;
}

static void
test_soc_from_rtc(void)
{
	assert(mtk6785_soc_from_rtc(0x0000) == 0);
	assert(mtk6785_soc_from_rtc(0x4900) == 73);     /* 73 percent in bits 14:8 */
	assert(mtk6785_soc_from_rtc(0x6400) == 100);
	assert(mtk6785_soc_from_rtc(0x6500) == -1);     /* above 100: not a charge */
	assert(mtk6785_soc_from_rtc(0x01ff) == 1);
}

static void
test_touch(void)
{
	uint8_t frame[63];
	struct mtk6785_fts_frame_info info;

	memset(frame, 0xff, sizeof(frame));
	frame[2] = 3;
	slot(frame, 0, 0, 1, 1079, 2399);
	slot(frame, 1, 0, 0, 0, 0);
	slot(frame, 2, 0, 2, 101, 200);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == 3);
	assert(info.down == 0x7 && info.up == 0 && info.points == 3 && info.active == 3);
	assert(events[0].type == HAKIOS_TOUCH_DOWN && events[0].finger == 1);
	assert(events[0].x == 65535 && events[0].y == 65535);
	assert(events[1].x == 0 && events[1].y == 0);

	/* Two UP records after the one active contact: retain their explicit order. */
	frame[2] = 1;
	slot(frame, 0, 2, 2, 103, 202);
	slot(frame, 1, 1, 1, 0, 0);
	slot(frame, 2, 1, 0, 0, 0);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == 2);
	assert(info.down == 0 && info.up == 0x3 && info.active == 1);
	assert(events[3].type == HAKIOS_TOUCH_UP && events[3].finger == 1 && events[3].x == 65535);
	assert(events[4].type == HAKIOS_TOUCH_UP && events[4].finger == 0);

	/* Reject the entire frame, not only the bad last record; keep the live contact. */
	slot(frame, 0, 2, 2, 104, 200);
	slot(frame, 1, 3, 1, 0, 0);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == MTK6785_FTS_BAD_RECORD);
	assert(info.down == 0 && info.up == 0);
	slot(frame, 1, 1, 2, 0, 0);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), NULL) == MTK6785_FTS_BAD_RECORD);
	frame[2] = 11;
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), NULL) == MTK6785_FTS_BAD_COUNT);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame) - 1, NULL) == MTK6785_FTS_BAD_LENGTH);
	assert(hakios_mtk6785_touch_frame(NULL, sizeof(frame), NULL) == MTK6785_FTS_BAD_LENGTH);

	/* A positive count mismatch is distinct from the live-at-zero case the vendor also rejects. */
	memset(frame, 0xff, sizeof(frame));
	slot(frame, 0, 2, 2, 104, 200);
	frame[2] = 0;
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == MTK6785_FTS_ACTIVE_AT_ZERO);
	assert(info.points == 0 && info.active == 1 && info.down == 0 && info.up == 0);
	frame[2] = 2;
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == MTK6785_FTS_COUNT_MISMATCH);
	assert(info.points == 2 && info.active == 1 && info.down == 0 && info.up == 0);
	frame[2] = 1;
	slot(frame, 1, 0, 6, 300, 400);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == MTK6785_FTS_COUNT_MISMATCH);
	assert(info.points == 1 && info.active == 2 && info.down == 0 && info.up == 0);
	assert(posted == 5);

	/* The threshold is measured from the last posted point, not the last noisy sample. */
	memset(frame, 0xff, sizeof(frame));
	frame[2] = 1;
	slot(frame, 0, 2, 2, 104, 200);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == 1);
	assert(info.down == 0 && info.up == 0 && info.active == 1);
	assert(events[5].type == HAKIOS_TOUCH_MOVE && events[5].finger == 2);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == 0);
	assert(info.down == 0 && info.up == 0);

	/* New contact, then synthesize UP for the missing one. An UP-only frame is valid. */
	slot(frame, 0, 0, 7, 305, 400);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == 2);
	assert(info.down == (1u << 7) && info.up == (1u << 2));
	assert(events[6].type == HAKIOS_TOUCH_DOWN && events[6].finger == 7);
	assert(events[7].type == HAKIOS_TOUCH_UP && events[7].finger == 2);
	frame[2] = 0;
	slot(frame, 0, 1, 7, 0, 0);
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == 1);
	assert(info.down == 0 && info.up == (1u << 7) && info.active == 0);
	assert(events[8].type == HAKIOS_TOUCH_UP && events[8].finger == 7);
	memset(frame, 0xff, sizeof(frame));
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), NULL) == MTK6785_FTS_BAD_COUNT);
	frame[2] = 0;
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), NULL) == MTK6785_FTS_NO_RECORDS);

	/* A frame can occupy all 10 slots with no end marker. */
	frame[2] = 10;
	for (unsigned i = 0; i < 10; i++) {
		slot(frame, i, 0, i, 500, 500);
	}
	assert(hakios_mtk6785_touch_frame(frame, sizeof(frame), &info) == 10);
	assert(info.down == 0x3ff && info.up == 0 && info.active == 10);
	assert(events[18].type == HAKIOS_TOUCH_DOWN && events[18].finger == 9);
	/* When the transport is shut down, release live fingers once at their last position. */
	posted = 0;
	assert(hakios_mtk6785_touch_release_all() == 10);
	assert(posted == 10 && events[9].type == HAKIOS_TOUCH_UP && events[9].finger == 9);
	assert(hakios_mtk6785_touch_release_all() == 0);
	assert(posted == 10);
}

struct fake_touch_regs {
	uint32_t regs[0x100 / 4];
	struct { uint32_t off, value; } writes[8];
	unsigned count;
	bool stuck;
};

static uint32_t
touch_read(void *arg, uint32_t off)
{
	struct fake_touch_regs *f = arg;

	assert(off % 4 == 0 && off < sizeof(f->regs));
	return f->regs[off / 4];
}

static void
touch_write(void *arg, uint32_t off, uint32_t value)
{
	struct fake_touch_regs *f = arg;

	assert(f->count < sizeof(f->writes) / sizeof(f->writes[0]));
	f->writes[f->count].off = off;
	f->writes[f->count++].value = value;
	if (!f->stuck) {
		switch (off) {
		case 0x028: f->regs[0x020 / 4] &= ~value; break;
		case 0x0b8: f->regs[0x0b0 / 4] &= ~value; break;
		case 0x084: f->regs[0x090 / 4] &= ~value; break;
		case 0x08c: f->regs[0x094 / 4] &= ~value; break;
		case 0x0a8: f->regs[0x0ac / 4] &= ~value; break;
		}
	}
}

static void
expect_touch_write(const struct fake_touch_regs *f, unsigned i, uint32_t off, uint32_t value)
{
	assert(i < f->count && f->writes[i].off == off && f->writes[i].value == value);
}

static void
test_touch_pins(void)
{
	struct fake_touch_regs pins = { 0 };
	const struct mtk6785_touch_mmio io = { &pins, touch_read, touch_write };

	mtk6785_touch_gpio_input(&io, 1);
	mtk6785_touch_gpio_output(&io, 2, false);
	mtk6785_touch_gpio_output(&io, 2, true);
	assert(pins.count == 5);
	expect_touch_write(&pins, 0, 0x008, 1u << 1); /* IRQ: DIR_CLR */
	expect_touch_write(&pins, 1, 0x108, 1u << 2); /* RESET: put low in latch before driving */
	expect_touch_write(&pins, 2, 0x004, 1u << 2);
	expect_touch_write(&pins, 3, 0x104, 1u << 2);
	expect_touch_write(&pins, 4, 0x004, 1u << 2);
}

static void
test_touch_clocks(void)
{
	struct fake_touch_regs top = { 0 }, infra = { 0 };
	const struct mtk6785_touch_mmio top_io = { &top, touch_read, touch_write };
	const struct mtk6785_touch_mmio infra_io = { &infra, touch_read, touch_write };
	struct mtk6785_touch_clocks clocks;

	top.regs[0x020 / 4] = 0x5a02;     /* LK chose parent 2, AXI already ungated */
	assert(mtk6785_touch_clocks_on(&top_io, &infra_io, &clocks));
	assert(top.count == 0 && clocks.axi_before == 0x5a02 && clocks.axi_after == 0x5a02);
	assert(infra.count == 3);
	expect_touch_write(&infra, 0, 0x084, 1u << 11);
	expect_touch_write(&infra, 1, 0x08c, 1u << 18);
	expect_touch_write(&infra, 2, 0x0a8, 1u << 18);

	top.regs[0x020 / 4] = 0x5a81;     /* gated, parent 1 must be preserved */
	top.regs[0x0b0 / 4] = 0xa582;
	infra.count = 0;
	assert(mtk6785_touch_clocks_on(&top_io, &infra_io, &clocks));
	assert(top.count == 3 && clocks.axi_after == 0x5a01 && clocks.i2c_after == 0xa500);
	expect_touch_write(&top, 0, 0x028, 1u << 7);
	expect_touch_write(&top, 1, 0x0b8, (1u << 7) | 3u);
	expect_touch_write(&top, 2, 0x008, 1u << 5); /* update I2C, never AXI */

	top = (struct fake_touch_regs){ .stuck = true };
	top.regs[0x0b0 / 4] = 1;
	infra.count = 0;
	assert(!mtk6785_touch_clocks_on(&top_io, &infra_io, &clocks));
	assert(clocks.i2c_after == 1);

	top = (struct fake_touch_regs){ 0 };
	infra = (struct fake_touch_regs){ .stuck = true };
	infra.regs[0x094 / 4] = 1u << 18;
	assert(!mtk6785_touch_clocks_on(&top_io, &infra_io, &clocks));
	assert(clocks.cg[1] == 1u << 18);
}

struct fake_i2c_poll {
	uint16_t status[4];
	unsigned reads, dma_reads, dma_busy_polls;
	uint64_t time;
};

static uint16_t
poll_status(void *arg)
{
	struct fake_i2c_poll *f = arg;
	unsigned i = f->reads++;

	return f->status[i < 4 ? i : 3];
}

static uint64_t
poll_ticks(void *arg)
{
	struct fake_i2c_poll *f = arg;

	return f->time;
}

static void
poll_pause(void *arg)
{
	struct fake_i2c_poll *f = arg;

	f->time++;
}

static bool
poll_dma_busy(void *arg)
{
	struct fake_i2c_poll *f = arg;

	return f->dma_reads++ < f->dma_busy_polls;
}

static void
test_touch_i2c_wait(void)
{
	struct fake_i2c_poll f = { .status = { 0, 0x10, 1 } }; /* repeated start is not completion */
	struct mtk6785_i2c_poll poll = {
		.context = &f, .status = poll_status, .ticks = poll_ticks, .pause = poll_pause, .timeout = 4,
	};
	uint16_t status = 0;

	assert(mtk6785_i2c_wait(&poll, &status) == MTK6785_I2C_DONE && status == 1 && f.reads == 3);
	for (unsigned bit = 1; bit <= 8; bit++) {
		if (bit == 4) {
			continue;
		}
		f = (struct fake_i2c_poll){ .status = { 1u | (1u << bit) } };
		assert(mtk6785_i2c_wait(&poll, &status) == MTK6785_I2C_ERROR);
		assert(status == f.status[0] && f.reads == 1); /* error beats completion */
	}
	f = (struct fake_i2c_poll){ .time = UINT64_MAX - 2 };
	assert(mtk6785_i2c_wait(&poll, &status) == MTK6785_I2C_EXPIRED && status == 0 && f.reads == 5);

	poll.dma_busy = poll_dma_busy;
	f = (struct fake_i2c_poll){ .status = { 1, 1, 1, 1 }, .dma_busy_polls = 2 };
	assert(mtk6785_i2c_wait(&poll, &status) == MTK6785_I2C_DONE && status == 1);
	assert(f.dma_reads == 3 && f.time == 2); /* don't touch RX while DMA_EN is nonzero */
	f = (struct fake_i2c_poll){ .status = { 1, 1, 1, 1 }, .dma_busy_polls = 5 };
	assert(mtk6785_i2c_wait(&poll, &status) == MTK6785_I2C_EXPIRED && f.dma_reads == 5);
	f = (struct fake_i2c_poll){ .status = { 1, 0x41 } }; /* DMA error as the channel drains */
	assert(mtk6785_i2c_wait(&poll, &status) == MTK6785_I2C_ERROR && status == 0x41);
}

static void
test_i2c_timing(void)
{
	const struct mtk6785_i2c_timing *fast = mtk6785_touch_i2c_timing(false);
	const struct mtk6785_i2c_timing *hs = mtk6785_touch_i2c_timing(true);

	assert(fast->io == 3 && fast->control == 0x28 && fast->timing == 0x0007);
	assert(fast->ltiming == 0x0008 && fast->hs == 0 && fast->hw_timeout == 0x0484 && fast->ext == 0x1801);
	assert(hs->io == 0 && hs->control == 0x22 && hs->timing == 0x0007);
	assert(hs->ltiming == 0x8407 && hs->hs == 0x0085 && hs->hw_timeout == 0x0514 && hs->ext == 0x0a0f);
}

static void
test_dma_reset_delay(unsigned usecs)
{
	assert(usecs == 5);
}

static void
test_i2c_dma_reset(void)
{
	struct fake_touch_regs dma = { 0 };
	const struct mtk6785_touch_mmio io = { &dma, touch_read, touch_write };

	assert(mtk6785_i2c_dma_reset(&io, test_dma_reset_delay));
	assert(dma.count == 4);
	expect_touch_write(&dma, 0, 0x04, 0); /* mask DMA interrupts */
	expect_touch_write(&dma, 1, 0x0c, 1); /* warm reset */
	expect_touch_write(&dma, 2, 0x0c, 0);
	expect_touch_write(&dma, 3, 0x00, 0); /* clear flag only once idle */
	/* A reset that does not idle the channel must stop the transport. */
	dma.count = 0;
	dma.regs[0x08 / 4] = 0x03;
	assert(!mtk6785_i2c_dma_reset(&io, test_dma_reset_delay));
	assert(dma.count == 3);
}

static void
test_ldo_wire(void)
{
	uint8_t msg[MT6360_LDO_WRITE_LEN], value = 0;
	const uint8_t good[] = { 0x40, 0x32 }, bad[] = { 0x40, 0x59 };

	/* i2c_smbus_write_i2c_block_data sends no count octet; the zero is not part of CRC8. */
	assert(mtk6785_ldo_write_msg(0x15, 0x8a, msg));
	assert(memcmp(msg, (const uint8_t[]){ 0x15, 0x8a, 0x75, 0 }, sizeof(msg)) == 0);
	assert(mtk6785_ldo_write_msg(0x11, 0x40, msg));
	assert(memcmp(msg, (const uint8_t[]){ 0x11, 0x40, 0x59, 0 }, sizeof(msg)) == 0);
	assert(!mtk6785_ldo_write_msg(0x51, 0x40, msg));
	assert(!mtk6785_ldo_read_value(0x11, bad, &value) && value == 0);
	assert(!mtk6785_ldo_read_value(0x51, good, &value) && value == 0);
	assert(mtk6785_ldo_read_value(0x11, good, &value) && value == 0x40);
}

/* Fake the vendor WACS2 FSM and check the exact ordering of all MMIO writes. */
struct fake_wacs {
	uint32_t state[8], writes[8];
	unsigned read_count, write_count;
	uint64_t clock;
};

static uint32_t
fake_read(void *arg, uint32_t offset)
{
	struct fake_wacs *f = arg;
	unsigned i = f->read_count++;

	assert(offset == 0xc24);
	return f->state[i < 8 ? i : 7];
}

static void
fake_write(void *arg, uint32_t offset, uint32_t value)
{
	struct fake_wacs *f = arg;

	assert(f->write_count + 2 <= 8);
	f->writes[f->write_count++] = offset;
	f->writes[f->write_count++] = value;
}

static uint64_t
fake_ticks(void *arg)
{
	struct fake_wacs *f = arg;

	return f->clock++;
}

static void
test_wacs(void)
{
	const uint32_t init = 1u << 22, valid = 6u << 16, busy = 2u << 16;
	struct fake_wacs f = { .state = { init | valid | 0x1111, init | valid, init, init | busy, init | valid | 0xa5a5 } };
	const struct mtk6785_wacs2 io = { &f, fake_read, fake_write, fake_ticks, 8 };
	const uint32_t expected[] = { 0xc28, 1, 0xc20, 0x150000, 0xc28, 1 };
	uint16_t value = 0;

	assert(mtk6785_wacs2_read(&io, 0x2a, &value) && value == 0xa5a5);
	assert(f.write_count == 6 && !memcmp(f.writes, expected, sizeof(expected)));
	assert(f.read_count == 5);

	f = (struct fake_wacs){ .state = { 0, valid } };
	assert(!mtk6785_wacs2_read(&io, 0x2a, &value));
	assert(f.write_count == 0 && value == 0xa5a5);
	assert(!mtk6785_wacs2_read(&io, 0x2b, &value) && f.read_count == 1);

	for (unsigned i = 0; i < 8; i++) {
		f.state[i] = init | busy;
	}
	f.write_count = f.read_count = 0;
	assert(!mtk6785_wacs2_read(&io, 0x2a, &value));
	assert(f.write_count == 0 && value == 0xa5a5);
	f.state[0] = init;
	f.read_count = 0;
	assert(!mtk6785_wacs2_read(&io, 0x2a, &value));
	assert(f.write_count == 2 && f.writes[0] == 0xc20 && value == 0xa5a5);

	f = (struct fake_wacs){ .state = { init, valid } };
	assert(!mtk6785_wacs2_read(&io, 0x2a, &value));
	assert(f.write_count == 2 && value == 0xa5a5);

	/* A write: the same idle wait, then bit 31, the word address and the data. */
	f = (struct fake_wacs){ .state = { init } };
	assert(mtk6785_wacs2_write(&io, 0x15ac, 40));
	assert(f.write_count == 2 && f.writes[0] == 0xc20 && f.writes[1] == 0x8ad60028);
	f = (struct fake_wacs){ .state = { init | valid, init } };
	assert(mtk6785_wacs2_write(&io, 0x15ac, 40) && f.write_count == 4 &&
	    f.writes[0] == 0xc28 && f.writes[2] == 0xc20);
	f = (struct fake_wacs){ .state = { init } };
	assert(!mtk6785_wacs2_write(&io, 0x15ad, 40) && f.write_count == 0);
	for (unsigned i = 0; i < 8; i++) {
		f.state[i] = init | busy;
	}
	f.write_count = f.read_count = 0;
	assert(!mtk6785_wacs2_write(&io, 0x15ac, 40) && f.write_count == 0);
}

static void
test_baton(void)
{
	/* BATON_CON2 bit 2: debounced result valid, bit 0: battery undetected. */
	assert(mtk6785_baton_presence(1, 0, 4, 0, 0, 4) == 1);
	assert(mtk6785_baton_presence(1, 0, 5, 2, 2, 5) == 0);
	assert(mtk6785_baton_presence(0, 0, 4, 0, 0, 4) == -1);
	assert(mtk6785_baton_presence(1, 2, 4, 0, 0, 4) == -1);
	assert(mtk6785_baton_presence(1, 0, 0, 0, 0, 0) == -1);
	assert(mtk6785_baton_presence(1, 0, 4, 2, 2, 5) == -1);
	assert(mtk6785_baton_presence(1, 0, 4, 2, 0, 4) == -1);
	assert(mtk6785_baton_presence(1, 0, 4, 0, 0, 0) == -1);
}

struct fake_meter {
	uint32_t initial, busy_polls, count;
	unsigned reads, writes;
};

static uint32_t
meter_read(void *arg, uint32_t offset)
{
	struct fake_meter *f = arg;

	switch (offset) {
	case 0x10c: return 0xabcfc143;
	case 0x110: return 0xfe112233;
	case 0x220:
		if (!f->writes) {
			return f->initial;
		}
		return f->reads++ < f->busy_polls ? 0x1010 : 0;
	case 0x224: return 0xf0000000u | f->count;
	default: assert(0); return 0;
	}
}

static void
meter_write(void *arg, uint32_t offset, uint32_t value)
{
	struct fake_meter *f = arg;
	static const uint32_t steps[][2] = {
		{0x10c, 0xabd9c140}, {0x110, 0x01112233}, {0x220, 0x1000}, {0x220, 0x1010},
		{0x220, 0}, {0x10c, 0xabcfc143}, {0x110, 0xfe112233},
	};

	assert(f->writes < sizeof(steps) / sizeof(steps[0]));
	assert(offset == steps[f->writes][0] && value == steps[f->writes][1]);
	f->writes++;
	if (value == 0x1010) {
		f->reads = 0;
	}
}

static void
meter_delay(unsigned us)
{
	assert(us == 10);
}

static void
test_mfg_clock(void)
{
	struct fake_meter f = { .busy_polls = 2, .count = 8271 };
	const struct mtk6785_mfg_meter io = { &f, meter_read, meter_write, meter_delay };
	uint16_t v[4] = { 0x801c, 0x1d, 0x1c, 0x801d };
	uint32_t uv = 0;

	assert(mtk6785_mfgpll_measure_khz(&io) == 420010 && f.writes == 7);
	assert(f.reads == 3);
	f = (struct fake_meter){ .initial = 0x1010 };
	assert(mtk6785_mfgpll_measure_khz(&io) == 0 && f.writes == 0);
	f = (struct fake_meter){ .busy_polls = 50, .count = 8271 };
	assert(mtk6785_mfgpll_measure_khz(&io) == 0 && f.writes == 7 && f.reads == 21);
	f = (struct fake_meter){ .count = 8271 };
	assert(mtk6785_mfgpll_rate_matches(mtk6785_mfgpll_measure_khz(&io), 420000));
	assert(!mtk6785_mfgpll_rate_matches(0, 420000));
	assert(!mtk6785_mfgpll_rate_matches(420000, 0));
	assert(!mtk6785_mfgpll_rate_matches(840000, 420000));
	assert(!mtk6785_mfgpll_rate_matches(415799, 420000));
	assert(mtk6785_mfgpll_rate_matches(415800, 420000));

	uint16_t vosel = 0;
	assert(mtk6785_vgpu_vosel(650000, &vosel) && vosel == 40);
	assert(mtk6785_vgpu_vosel(575000, &vosel) && vosel == 28);
	assert(!mtk6785_vgpu_vosel(650001, &vosel));
	assert(!mtk6785_vgpu_vosel(399999, &vosel));
	assert(!mtk6785_vgpu_vosel(400000u + 0x7fu * 6250u + 6250u, &vosel));

	assert(mtk6785_vgpu_uv(v, &uv) && uv == 575000);
	v[1] = v[3] = 27;
	assert(mtk6785_vgpu_uv(v, &uv) && uv == 568750);
	v[1]++;
	assert(!mtk6785_vgpu_uv(v, &uv) && uv == 568750);
	v[1]--;
	v[2]++;
	assert(!mtk6785_vgpu_uv(v, &uv) && uv == 568750);
}

int
main(void)
{
	test_soc_from_rtc();
	test_touch();
	test_touch_pins();
	test_touch_clocks();
	test_touch_i2c_wait();
	test_i2c_timing();
	test_i2c_dma_reset();
	test_ldo_wire();
	test_wacs();
	test_baton();
	test_mfg_clock();
	puts("mt6785: FT5452, touch pins/clocks/I2C/DMA, LDO wire, WACS2, BATON and MFG clock tests passed");
	return 0;
}
