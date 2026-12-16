/*
 * The OnePlus 12's CPU clock hardware (SM8650 "EPSS", compatible qcom,cpufreq-epss): its frequency
 * table and the governor's choice of a level, free of kernel headers so that
 * tools/tests/waffle-epss.fixture.c can run them on a build machine.
 *
 * Register layout from Linux drivers/cpufreq/qcom-cpufreq-hw.c (epss_soc_data); every domain is a
 * page of its own (the phone's device tree: 0x17d91000, 0x17d92000, 0x17d93000, 0x17d94000).
 *   0x000 enable          bit 0: the hardware runs this domain
 *   0x020 domain state    [7:0] the L value the domain runs at now, after the limits hardware (LMh)
 *   0x0b0 DCVS control    bit 0: one request per core (perf state +4 per core) instead of one per domain
 *   0x100 frequency table 40 rows of 4 bytes: [31:30] source (0: the alternate PLL / 2, else the
 *                         crystal times [7:0]), [18:16] core count (1 marks the boost row)
 *   0x200 voltage table   [11:0] millivolts
 *   0x320 perf state      the row asked for
 * A row repeated means the end of the table; a boost row followed by its repeat is the boost level.
 */
#ifndef ANNIBALE_EPSS_PROTO_H
#define ANNIBALE_EPSS_PROTO_H

#define EPSS_REG_ENABLE         0x000
#define EPSS_REG_DOMAIN_STATE   0x020
#define EPSS_REG_DCVS_CTRL      0x0b0
#define EPSS_REG_FREQ_LUT       0x100
#define EPSS_REG_VOLT_LUT       0x200
#define EPSS_REG_PERF_STATE     0x320
#define EPSS_LUT_ROWS           40u
#define EPSS_TURBO_CORE_COUNT   1u
#define EPSS_XO_HZ              19200000u
#define EPSS_ALT_HZ             300000000u      /* gpll0 600 MHz / 2: the rate of a source-0 row */
#define EPSS_DOMAINS            4u
#define EPSS_CORES              8u

/*
 * Which domain each core is in, by core number (MPIDR affinity 1; all eight are in affinity-2
 * cluster 0 on this chip): the phone's device tree, qcom,freq-domain of /cpus/cpu@N00.
 * Domain 0: cores 0-1 (Cortex-A520); 3: cores 2-4 (A720); 1: cores 5-6 (A720); 2: core 7 (X4).
 */
static const uint8_t epss_core_domain[EPSS_CORES] = { 0, 0, 3, 3, 3, 1, 1, 2 };

struct epss_level {
	uint32_t row;                   /* what the perf state register takes */
	uint32_t khz;
	uint32_t mv;
	bool boost;
};

/*
 * Reads a domain's table into levels[] (slowest first, rows as the hardware numbers them) and returns
 * how many there are; the boost level, if any, only with with_boost.
 */
static inline uint32_t
epss_parse_lut(const uint32_t *freq_rows, const uint32_t *volt_rows, bool with_boost, struct epss_level *levels)
{
	uint32_t count = 0, prev_khz = 0;
	bool prev_turbo = false;

	for (uint32_t i = 0; i < EPSS_LUT_ROWS; i++) {
		uint32_t data = freq_rows[i];
		uint32_t source = data >> 30, lval = data & 0xff, cores = (data >> 16) & 7;
		uint32_t khz = source ? EPSS_XO_HZ / 1000 * lval : EPSS_ALT_HZ / 1000;
		uint32_t mv = volt_rows ? (volt_rows[i] & 0xfff) : 0;

		if (i > 0 && khz == prev_khz) {
			if (prev_turbo && with_boost && count < EPSS_LUT_ROWS) {
				levels[count++] = (struct epss_level){ .row = i - 1, .khz = prev_khz, .mv = mv, .boost = true };
			}
			break;
		}
		if (khz == 0) {
			break;
		}
		prev_turbo = cores == EPSS_TURBO_CORE_COUNT;
		if (!prev_turbo) {
			levels[count++] = (struct epss_level){ .row = i, .khz = khz, .mv = mv, .boost = false };
		}
		prev_khz = khz;
	}
	return count;
}

/* the level that the domain's L value (domain state) stands for, or the nearest slower one */
static inline uint32_t
epss_level_of_khz(const struct epss_level *levels, uint32_t count, uint32_t khz)
{
	uint32_t at = 0;

	for (uint32_t i = 0; i < count; i++) {
		if (levels[i].khz <= khz) {
			at = i;
		}
	}
	return at;
}

/* the slowest level at or above khz; the fastest if none is */
static inline uint32_t
epss_level_at_least(const struct epss_level *levels, uint32_t count, uint32_t khz)
{
	for (uint32_t i = 0; i < count; i++) {
		if (levels[i].khz >= khz) {
			return i;
		}
	}
	return count ? count - 1 : 0;
}

/*
 * The governor's choice for one domain, as on the K90 (annibale_cpufreq.c): the slowest level that
 * would have left its busiest core `target` thousandths busy; at least `floor` (a touch's boost); never
 * above `limit` (the thermal limit and the ceiling, whichever is lower). `busy` is in thousandths of the
 * last tick at level `now`.
 */
static inline uint32_t
epss_want(const struct epss_level *levels, uint32_t count, uint32_t now, uint32_t busy, uint32_t target,
    uint32_t floor, uint32_t limit)
{
	uint64_t need_khz;
	uint32_t want;

	if (count == 0) {
		return 0;
	}
	if (now >= count) {
		now = count - 1;
	}
	if (target == 0) {
		target = 800;
	}
	need_khz = (uint64_t)levels[now].khz * busy / target;
	want = epss_level_at_least(levels, count, need_khz > UINT32_MAX ? UINT32_MAX : (uint32_t)need_khz);
	if (want < floor) {
		want = floor;
	}
	if (limit < count && want > limit) {
		want = limit;
	}
	return want;
}

/*
 * A step of the thermal limit, the way Linux's step_wise moves a cooling device (and the K90's
 * governor does): one level down each tick at `hot` tenths of a degree or more, one level up every
 * `rise_ticks` ticks under `release`, the slowest level at once at `cut` or without a reading.
 */
static inline uint32_t
epss_thermal_step(uint32_t limit, uint32_t count, int32_t tenths, bool valid, int32_t hot, int32_t release,
    int32_t cut, uint32_t rise_ticks, uint32_t *cool_ticks)
{
	if (count == 0) {
		return 0;
	}
	if (limit >= count) {
		limit = count - 1;
	}
	if (!valid || tenths >= cut) {
		*cool_ticks = 0;
		return 0;
	}
	if (tenths >= hot) {
		*cool_ticks = 0;
		return limit > 0 ? limit - 1 : 0;
	}
	if (tenths < release && limit < count - 1) {
		if (++*cool_ticks >= rise_ticks) {
			*cool_ticks = 0;
			return limit + 1;
		}
		return limit;
	}
	*cool_ticks = 0;
	return limit;
}

/* tsens v2 status register: [11:0] signed tenths of a degree, bit 21 valid */
static inline bool
epss_tsens_reading(uint32_t status, int32_t *tenths)
{
	int32_t t = (int32_t)(status & 0xfff);

	if (t & 0x800) {
		t -= 0x1000;
	}
	*tenths = t;
	return (status & (1u << 21)) != 0;
}

#endif /* ANNIBALE_EPSS_PROTO_H */
