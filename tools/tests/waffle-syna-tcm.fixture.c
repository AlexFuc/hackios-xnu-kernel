/*
 * Host test of the OnePlus 12 touch protocol (xnu/files/bsd/dev/annibale/annibale_syna_tcm_proto.h):
 *   cc -std=c11 -Wall -Wextra -Werror -o /tmp/syna tools/tests/waffle-syna-tcm.fixture.c && /tmp/syna
 * Reports are built bit by bit from a touch report layout, as the chip would send them, then read back.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../xnu/files/bsd/dev/annibale/annibale_syna_tcm_proto.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

struct writer {
	uint8_t buf[256];
	uint32_t bit;
};

static void
put(struct writer *w, uint32_t value, uint32_t bits)
{
	for (uint32_t i = 0; i < bits; i++, w->bit++) {
		if (value >> i & 1) {
			w->buf[w->bit / 8] |= (uint8_t)(1u << (w->bit % 8));
		}
	}
}

static void
pad(struct writer *w)
{
	w->bit = (w->bit + 7) / 8 * 8;
}

static uint32_t
bytes(const struct writer *w)
{
	return (w->bit + 7) / 8;
}

/* a layout of the common kind: timestamp, active count, then per active object index/class/x/y/z/widths */
static const uint8_t active_config[] = {
	SYNA_TC_TIMESTAMP, 32,
	SYNA_TC_ACTIVE_COUNT, 8,
	SYNA_TC_FOREACH_ACTIVE,
	SYNA_TC_INDEX, 4, SYNA_TC_CLASSIFICATION, 4,
	SYNA_TC_X, 16, SYNA_TC_Y, 16, SYNA_TC_Z, 8, SYNA_TC_X_WIDTH, 8, SYNA_TC_Y_WIDTH, 8,
	SYNA_TC_FOREACH_END,
	SYNA_TC_PAD,
	0x11, 8,                /* frame rate: unknown here, only skipped */
	SYNA_TC_END,
};

static void
object(struct writer *w, uint32_t index, uint32_t class, uint32_t x, uint32_t y)
{
	put(w, index, 4);
	put(w, class, 4);
	put(w, x, 16);
	put(w, y, 16);
	put(w, 40, 8);
	put(w, 5, 8);
	put(w, 6, 8);
}

static void
test_bits(void)
{
	const uint8_t r[] = { 0xb4, 0x5a, 0xff, 0x01 };

	CHECK(syna_bits(r, 4, 0, 4) == 0x4);
	CHECK(syna_bits(r, 4, 4, 4) == 0xb);
	CHECK(syna_bits(r, 4, 0, 16) == 0x5ab4);
	CHECK(syna_bits(r, 4, 4, 12) == 0x5ab);
	CHECK(syna_bits(r, 4, 3, 7) == ((0x5ab4 >> 3) & 0x7f));
	CHECK(syna_bits(r, 4, 0, 32) == 0x01ff5ab4);
	CHECK(syna_bits(r, 4, 30, 4) == 0);         /* past the end */
	CHECK(syna_bits(r, 4, 0, 0) == 0);
	CHECK(syna_bits(r, 4, 0, 33) == 0);
}

static void
test_active_two_fingers(void)
{
	struct writer w = { 0 };
	struct syna_object o[SYNA_MAX_OBJECTS];

	put(&w, 0x12345678, 32);
	put(&w, 2, 8);
	object(&w, 0, SYNA_OBJECT_FINGER, 7200, 15840);
	object(&w, 3, SYNA_OBJECT_GLOVED, 14399, 1);
	pad(&w);
	put(&w, 120, 8);
	int n = syna_parse_touch(active_config, sizeof(active_config), w.buf, bytes(&w), o, 10);
	CHECK(n == 2);
	CHECK(o[0].status == SYNA_OBJECT_FINGER && o[0].x == 7200 && o[0].y == 15840 && o[0].z == 40);
	CHECK(o[0].x_width == 5 && o[0].y_width == 6);
	CHECK(o[3].status == SYNA_OBJECT_GLOVED && o[3].x == 14399 && o[3].y == 1);
	CHECK(o[1].status == SYNA_OBJECT_NONE && o[2].status == SYNA_OBJECT_NONE);
}

static void
test_active_none(void)
{
	struct writer w = { 0 };
	struct syna_object o[SYNA_MAX_OBJECTS];

	o[0].status = SYNA_OBJECT_FINGER;           /* left over from the last report: must be cleared */
	put(&w, 1, 32);
	put(&w, 0, 8);
	pad(&w);
	put(&w, 120, 8);
	CHECK(syna_parse_touch(active_config, sizeof(active_config), w.buf, bytes(&w), o, 10) == 0);
	CHECK(o[0].status == SYNA_OBJECT_NONE);
}

/* every object slot, no count: the loop runs max_objects times */
static void
test_foreach_all(void)
{
	static const uint8_t config[] = {
		SYNA_TC_FOREACH,
		SYNA_TC_CLASSIFICATION, 8, SYNA_TC_X, 16, SYNA_TC_Y, 16,
		SYNA_TC_FOREACH_END,
		SYNA_TC_END,
	};
	struct writer w = { 0 };
	struct syna_object o[SYNA_MAX_OBJECTS];

	for (uint32_t i = 0; i < 10; i++) {
		put(&w, i == 4 ? SYNA_OBJECT_FINGER : SYNA_OBJECT_NONE, 8);
		put(&w, i == 4 ? 100 : 0, 16);
		put(&w, i == 4 ? 200 : 0, 16);
	}
	CHECK(syna_parse_touch(config, sizeof(config), w.buf, bytes(&w), o, 10) == 10);
	CHECK(o[4].status == SYNA_OBJECT_FINGER && o[4].x == 100 && o[4].y == 200);
	CHECK(o[3].status == SYNA_OBJECT_NONE && o[5].status == SYNA_OBJECT_NONE);
}

/* active objects without a count: as many as the report holds */
static void
test_active_without_count(void)
{
	static const uint8_t config[] = {
		SYNA_TC_FOREACH_ACTIVE,
		SYNA_TC_INDEX, 8, SYNA_TC_CLASSIFICATION, 8, SYNA_TC_X, 16, SYNA_TC_Y, 16,
		SYNA_TC_FOREACH_END,
		SYNA_TC_END,
	};
	struct writer w = { 0 };
	struct syna_object o[SYNA_MAX_OBJECTS];

	put(&w, 1, 8); put(&w, SYNA_OBJECT_FINGER, 8); put(&w, 11, 16); put(&w, 12, 16);
	put(&w, 2, 8); put(&w, SYNA_OBJECT_FINGER, 8); put(&w, 21, 16); put(&w, 22, 16);
	CHECK(syna_parse_touch(config, sizeof(config), w.buf, bytes(&w), o, 10) == 2);
	CHECK(o[1].x == 11 && o[1].y == 12 && o[2].x == 21 && o[2].y == 22);
}

/* an index past the objects asked for, a truncated report, and layouts that cannot be followed */
static void
test_hostile(void)
{
	struct writer w = { 0 };
	struct syna_object o[SYNA_MAX_OBJECTS];
	static const uint8_t empty_loop[] = { SYNA_TC_FOREACH_ACTIVE, SYNA_TC_PAD, SYNA_TC_FOREACH_END, SYNA_TC_END };
	static const uint8_t no_width[] = { SYNA_TC_X };

	put(&w, 0, 32);
	put(&w, 1, 8);
	object(&w, 15, SYNA_OBJECT_FINGER, 1, 2);   /* index 15 of 10 slots: dropped */
	CHECK(syna_parse_touch(active_config, sizeof(active_config), w.buf, bytes(&w), o, 10) == 1);
	for (int i = 0; i < 10; i++) {
		CHECK(o[i].status == SYNA_OBJECT_NONE);
	}
	CHECK(syna_parse_touch(active_config, sizeof(active_config), w.buf, 5, o, 10) == 1);  /* cut short */
	CHECK(syna_parse_touch(empty_loop, sizeof(empty_loop), w.buf, bytes(&w), o, 10) == -1);
	CHECK(syna_parse_touch(no_width, sizeof(no_width), w.buf, bytes(&w), o, 10) == -1);
	CHECK(syna_parse_touch(active_config, 0, w.buf, bytes(&w), o, 10) == 0);
}

static void
test_frames(void)
{
	const uint8_t idle[] = { 0xa5, 0x00, 0x00, 0x00, 0x5a };
	const uint8_t touch[] = { 0xa5, 0x11, 0x2c, 0x01 };
	const uint8_t nothing[] = { 0xff, 0xff, 0xff, 0xff };
	uint8_t code;
	uint32_t length;
	uint8_t out[8];
	const uint8_t dc[3] = { SYNA_DC_LBP_HBP, 2, 0 };

	CHECK(syna_header(idle, &code, &length) && code == SYNA_STATUS_IDLE && length == 0);
	CHECK(syna_header(touch, &code, &length) && code == SYNA_REPORT_TOUCH && length == 300);
	CHECK(!syna_header(nothing, &code, &length));
	CHECK(syna_command(out, SYNA_CMD_SET_DYNAMIC_CONFIG, dc, 3) == 6);
	CHECK(memcmp(out, (const uint8_t[]){ 0x24, 3, 0, 0x11, 2, 0 }, 6) == 0);
	CHECK(syna_command(out, SYNA_CMD_IDENTIFY, NULL, 0) == 3 && out[0] == 2 && out[1] == 0 && out[2] == 0);
}

static void
test_packets(void)
{
	uint8_t id[32] = { 2, SYNA_MODE_APPLICATION };
	uint8_t app_info[44] = { 0 };
	struct syna_identify ident;
	struct syna_app_info app;

	memcpy(id + 2, "s3910\x01xx", 8);
	id[18] = 0x78; id[19] = 0x56; id[20] = 0x34; id[21] = 0x12;
	id[22] = 0x00; id[23] = 0x01;
	CHECK(syna_parse_identify(id, sizeof(id), &ident));
	CHECK(ident.mode == SYNA_MODE_APPLICATION && ident.version == 2);
	CHECK(ident.build_id == 0x12345678 && ident.max_write == 256);
	CHECK(strncmp(ident.part, "s3910", 5) == 0 && ident.part[5] == 0);
	CHECK(!syna_parse_identify(id, 20, &ident));

	app_info[2] = 0;                    /* status good */
	app_info[14] = 80;                  /* touch report up to 80 bytes */
	app_info[32] = 14400 & 0xff; app_info[33] = 14400 >> 8;
	app_info[34] = 31680 & 0xff; app_info[35] = 31680 >> 8;
	app_info[36] = 10;
	app_info[40] = 38; app_info[42] = 17;
	CHECK(syna_parse_app_info(app_info, sizeof(app_info), &app));
	CHECK(app.max_x == 14400 && app.max_y == 31680 && app.max_objects == 10 && app.max_touch_report == 80);
	CHECK(app.rows == 38 && app.cols == 17 && app.status == 0);
	CHECK(!syna_parse_app_info(app_info, 30, &app));
}

int
main(void)
{
	test_bits();
	test_active_two_fingers();
	test_active_none();
	test_foreach_all();
	test_active_without_count();
	test_hostile();
	test_frames();
	test_packets();
	printf(failures ? "%d FAILED\n" : "all passed\n", failures);
	return failures != 0;
}
