#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hakios.mtk6785_rompatch.h"

#define WINDOW 0x400000u

struct emi {
	uint8_t *mem;
	bool corrupt_read;
	unsigned writes;
};

static void
w(void *c, uint32_t off, const uint8_t *d, uint32_t n)
{
	struct emi *e = c;

	e->writes++;
	memcpy(e->mem + off, d, n);
}

static void
r(void *c, uint32_t off, uint8_t *d, uint32_t n)
{
	struct emi *e = c;

	memcpy(d, e->mem + off, n);
	if (e->corrupt_read && n > 3) {
		d[3] ^= 0x40;
	}
}

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static uint8_t *
make_file(size_t size)
{
	uint8_t *f = malloc(size);

	for (size_t i = 0; i < size; i++) {
		f[i] = (uint8_t)(i * 7 + 3);
	}
	memcpy(f, "20190101010101\0\0", 16);
	memcpy(f + 16, "ABCD", 4);
	f[20] = 0x00; f[21] = 0x8a; f[22] = 0x00; f[23] = 0x8a;
	f[24] = 0x78; f[25] = 0x56; f[26] = 0x34; f[27] = 0x12;
	f[28] = 0x02; f[29] = 0; f[30] = 0; f[31] = 0;
	f[32] = 1; f[33] = 0; f[34] = 0; f[35] = 0x80;
	return f;
}

int
main(void)
{
	struct emi e = { calloc(1, WINDOW), false, 0 };
	struct mtk6785_rompatch_sink sink = { &e, w, r };
	struct mtk6785_rompatch_header h;
	uint32_t body = 0;
	size_t mcu = 122904;
	uint8_t *f = make_file(mcu);

	CHECK(mtk6785_rompatch_parse(f, mcu, 0, WINDOW, &h, &body) == MTK6785_ROMPATCH_OK);
	CHECK(body == 0x1dfe8);
	CHECK(h.hw == 0x8a00 && h.sw == 0x8a00);
	CHECK(h.address == 0x12345678u && h.type == 2 && h.crc[0] == 0x80000001u &&
	    h.crc[3] == ((uint32_t)f[44] | ((uint32_t)f[45] << 8) | ((uint32_t)f[46] << 16) | ((uint32_t)f[47] << 24)));
	CHECK(memcmp(h.platform, "ABCD", 4) == 0 && memcmp(h.date, "2019", 4) == 0);

	CHECK(mtk6785_rompatch_install(&sink, f, mcu, 0, WINDOW, &h, &body) == MTK6785_ROMPATCH_OK);
	CHECK(memcmp(e.mem, f + 48, body) == 0);
	CHECK(e.writes == 1);

	CHECK(mtk6785_rompatch_parse(f, 48, 0, WINDOW, NULL, NULL) == MTK6785_ROMPATCH_SHORT);
	CHECK(mtk6785_rompatch_parse(f, 10, 0, WINDOW, NULL, NULL) == MTK6785_ROMPATCH_SHORT);
	CHECK(mtk6785_rompatch_parse(f, 49, WINDOW - 1, WINDOW, NULL, NULL) == MTK6785_ROMPATCH_OK);
	CHECK(mtk6785_rompatch_parse(f, 50, WINDOW - 1, WINDOW, NULL, NULL) == MTK6785_ROMPATCH_OUT_OF_WINDOW);
	CHECK(mtk6785_rompatch_parse(f, mcu, WINDOW + 1, WINDOW, NULL, NULL) == MTK6785_ROMPATCH_OUT_OF_WINDOW);
	CHECK(mtk6785_rompatch_parse(f, mcu, 0xffffffffu, WINDOW, NULL, NULL) == MTK6785_ROMPATCH_OUT_OF_WINDOW);

	e.writes = 0;
	e.corrupt_read = true;
	CHECK(mtk6785_rompatch_install(&sink, f, mcu, 0, WINDOW, NULL, NULL) == MTK6785_ROMPATCH_VERIFY_FAILED);
	e.corrupt_read = false;

	{
		size_t wifi = 197756, bt = 571025;
		uint8_t *g = make_file(wifi), *b = make_file(bt);

		CHECK(mtk6785_rompatch_install(&sink, g, wifi, 0x140000, WINDOW, NULL, &body) == MTK6785_ROMPATCH_OK);
		CHECK(body == 0x3044c);
		CHECK(mtk6785_rompatch_install(&sink, b, bt, 0x80000, WINDOW, NULL, &body) == MTK6785_ROMPATCH_OK);
		CHECK(body == 0x8b661);
		CHECK(memcmp(e.mem + 0x140000, g + 48, 0x3044c) == 0);
		CHECK(memcmp(e.mem + 0x80000, b + 48, 0x8b661) == 0);
		free(g);
		free(b);
	}
	CHECK(mtk6785_fnv1a((const uint8_t *)"", 0) == 0x811c9dc5u);
	CHECK(mtk6785_fnv1a((const uint8_t *)"a", 1) == 0xe40c292cu);

	printf(failures ? "FAILED: %d\n" : "all passed\n", failures);
	free(f);
	free(e.mem);
	return failures != 0;
}
