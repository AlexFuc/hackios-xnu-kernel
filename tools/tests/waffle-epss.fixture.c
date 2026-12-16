/*
 * Host test of the OnePlus 12 CPU clock table and governor steps
 * (xnu/files/bsd/dev/annibale/annibale_epss_proto.h):
 *   cc -std=c11 -Wall -Wextra -Werror -o /tmp/epss tools/tests/waffle-epss.fixture.c && /tmp/epss
 * The tables are built the way the hardware lays them out, with the levels ColorOS lists for the
 * phone's domains (scaling_available_frequencies).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "../../xnu/files/bsd/dev/annibale/annibale_epss_proto.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint32_t
row(uint32_t source, uint32_t cores, uint32_t lval)
{
	return source << 30 | cores << 16 | lval;
}

/* cores 0-1: 364.8 .. 2265.6 MHz, 18 levels (19.2 MHz * 19 .. * 118) */
static const uint32_t silver_lval[] = { 19, 24, 29, 35, 41, 47, 53, 59, 65, 70, 76, 82, 88, 94, 100, 106, 112, 118 };

static uint32_t
build(uint32_t *freq, const uint32_t *lvals, uint32_t n, bool turbo)
{
	uint32_t i = 0;

	for (; i < n; i++) {
		freq[i] = row(1, 2, lvals[i]);
	}
	if (turbo) {
		freq[i++] = row(1, EPSS_TURBO_CORE_COUNT, lvals[n - 1] + 13);       /* the boost row */
		freq[i] = freq[i - 1];                                               /* repeated: the end */
		i++;
	} else {
		freq[i] = freq[i - 1];
		i++;
	}
	for (uint32_t j = i; j < EPSS_LUT_ROWS; j++) {
		freq[j] = freq[i - 1];
	}
	return i;
}

static void
test_lut(void)
{
	uint32_t freq[EPSS_LUT_ROWS], volt[EPSS_LUT_ROWS];
	struct epss_level l[EPSS_LUT_ROWS];
	uint32_t n;

	for (uint32_t i = 0; i < EPSS_LUT_ROWS; i++) {
		volt[i] = 500 + 10 * i;
	}
	build(freq, silver_lval, 18, false);
	n = epss_parse_lut(freq, volt, false, l);
	CHECK(n == 18);
	CHECK(l[0].khz == 364800 && l[0].row == 0 && l[0].mv == 500);
	CHECK(l[17].khz == 2265600 && l[17].row == 17 && !l[17].boost);

	build(freq, silver_lval, 18, true);
	CHECK(epss_parse_lut(freq, volt, false, l) == 18);          /* boost left out */
	n = epss_parse_lut(freq, volt, true, l);
	CHECK(n == 19 && l[18].boost && l[18].row == 18 && l[18].khz == 19200 * 131);

	/* a source-0 first row runs at the alternate PLL / 2 */
	freq[0] = row(0, 2, 0);
	n = epss_parse_lut(freq, volt, false, l);
	CHECK(n == 18 && l[0].khz == 300000 && l[1].khz == 460800);

	/* nothing programmed: one source-0 row, repeated (the driver wants two levels or more) */
	for (uint32_t i = 0; i < EPSS_LUT_ROWS; i++) {
		freq[i] = 0;
	}
	CHECK(epss_parse_lut(freq, volt, true, l) == 1);
	/* a source-1 row with L value 0 ends the table */
	freq[0] = row(1, 2, 0);
	CHECK(epss_parse_lut(freq, volt, true, l) == 0);
}

static void
test_choice(void)
{
	uint32_t freq[EPSS_LUT_ROWS];
	struct epss_level l[EPSS_LUT_ROWS];
	uint32_t n;

	build(freq, silver_lval, 18, false);
	n = epss_parse_lut(freq, NULL, false, l);

	CHECK(epss_level_at_least(l, n, 2000000) == 15);               /* 2035.2 */
	CHECK(epss_level_at_least(l, n, 9000000) == 17);
	CHECK(epss_level_of_khz(l, n, 1500000) == 10);                 /* 1459.2 */
	CHECK(epss_level_of_khz(l, n, 100) == 0);

	/* at 1459.2 MHz and fully busy: 1459.2/0.8 = 1824 -> 1804.8 is short, 1920 */
	CHECK(epss_want(l, n, 10, 1000, 800, 0, n - 1) == 14);
	/* idle: the slowest */
	CHECK(epss_want(l, n, 10, 0, 800, 0, n - 1) == 0);
	/* a touch's floor */
	CHECK(epss_want(l, n, 10, 0, 800, 12, n - 1) == 12);
	/* the limit wins over the floor */
	CHECK(epss_want(l, n, 10, 1000, 800, 12, 5) == 5);
	/* a level past the table is read as the fastest */
	CHECK(epss_want(l, n, 99, 1000, 800, 0, n - 1) == 17);
	CHECK(epss_want(l, 0, 0, 1000, 800, 0, 0) == 0);
}

static void
test_thermal(void)
{
	uint32_t cool = 0, limit = 17;

	limit = epss_thermal_step(limit, 18, 600, true, 900, 820, 950, 4, &cool);
	CHECK(limit == 17);
	limit = epss_thermal_step(limit, 18, 905, true, 900, 820, 950, 4, &cool);
	CHECK(limit == 16);
	limit = epss_thermal_step(limit, 18, 905, true, 900, 820, 950, 4, &cool);
	CHECK(limit == 15);
	limit = epss_thermal_step(limit, 18, 850, true, 900, 820, 950, 4, &cool);   /* in between: held */
	CHECK(limit == 15 && cool == 0);
	for (int i = 0; i < 3; i++) {
		limit = epss_thermal_step(limit, 18, 700, true, 900, 820, 950, 4, &cool);
	}
	CHECK(limit == 15);
	limit = epss_thermal_step(limit, 18, 700, true, 900, 820, 950, 4, &cool);
	CHECK(limit == 16);
	CHECK(epss_thermal_step(16, 18, 951, true, 900, 820, 950, 4, &cool) == 0);
	CHECK(epss_thermal_step(16, 18, 400, false, 900, 820, 950, 4, &cool) == 0);
	CHECK(epss_thermal_step(0, 18, 905, true, 900, 820, 950, 4, &cool) == 0);
}

static void
test_tsens(void)
{
	int32_t t;

	CHECK(epss_tsens_reading((1u << 21) | 452, &t) && t == 452);
	CHECK(epss_tsens_reading((1u << 21) | 0xff6, &t) && t == -10);   /* -1.0 C */
	CHECK(!epss_tsens_reading(452, &t) && t == 452);
}

static void
test_core_map(void)
{
	uint32_t per[EPSS_DOMAINS] = { 0 };

	for (uint32_t c = 0; c < EPSS_CORES; c++) {
		per[epss_core_domain[c]]++;
	}
	CHECK(per[0] == 2 && per[1] == 2 && per[2] == 1 && per[3] == 3);
	CHECK(epss_core_domain[7] == 2 && epss_core_domain[2] == 3 && epss_core_domain[5] == 1);
}

int
main(void)
{
	test_lut();
	test_choice();
	test_thermal();
	test_tsens();
	test_core_map();
	printf(failures ? "%d FAILED\n" : "all passed\n", failures);
	return failures != 0;
}
