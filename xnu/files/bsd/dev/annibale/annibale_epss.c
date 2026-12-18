/*
 * The clock of the processor cores on the OnePlus 12 (waffle, SM8650). Unlike the K90, whose CPUCP
 * firmware is asked through SCMI (annibale_cpufreq.c), this chip's clock hardware ("EPSS") is asked
 * directly: every frequency domain has a table of levels and a register that takes the row wanted.
 * The limits hardware (LMh) still caps the clock by itself when it must; the domain state register
 * says where a domain really runs. Layout: annibale_epss_proto.h.
 *
 * Domains (the phone's device tree): 0 = cores 0-1, 3 = cores 2-4, 1 = cores 5-6, 2 = core 7. Only a
 * domain with a core that runs this kernel is governed; the others are left where they are.
 *
 * Boot-arg cpufreq=2 only reports (the tables, the level each domain is at, temperatures every 30 s);
 * cpufreq=1 governs, every TICK_MS, as the K90's governor does:
 *   - the busiest of the domain's cores decides: the slowest level that would have left it 80% busy,
 *     at once when faster, after DOWN_MS of wanting less when slower;
 *   - a touch keeps it at BOOST_MHZ or faster for BOOST_MS;
 *   - never faster than cpufreq_mhz=N when set; the boost level only with cpufreq_boost=1;
 *   - a thermal limit over every CPU sensor (tsens0 1-14, tsens1 1-5): one level down a tick at
 *     HOT_TENTHS, one up every RISE_TICKS under RELEASE_TENTHS, the slowest level at once at
 *     CUT_TENTHS or with no valid reading. (Stock trips are higher: 108 C passive, 115 C reset.)
 *     And the K90's battery rule: at 42 C no faster than the boost level, at 45 C the slowest.
 * cpufreq=3 holds the ceiling instead, under the same temperature rules.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);

#include "annibale_epss_proto.h"

#define EPSS_PHYS(d)            (0x17d91000UL + 0x1000UL * (d))
#define TICK_MS                 50
#define DOWN_MS                 200
#define BOOST_MS                300
#define BOOST_MHZ               2400
#define BUSY_TARGET             800
#define REPORT_MS               30000
#define HOT_TENTHS              900
#define RELEASE_TENTHS          820
#define CUT_TENTHS              950
#define RISE_TICKS              4
#define TSENS_STALE_MS          200
#define BATT_WARM_C             42
#define BATT_HOT_C              45

static const struct {
	vm_offset_t phys;
	uint32_t first, last;
} cpu_sensors[] = {
	{ 0x0c228000, 1, 14 },  /* tsens0: cpuss-0..3, cpu-2-*, cpu-1-0-*, cpu-1-1-* */
	{ 0x0c229000, 1, 5 },   /* tsens1: cpu-1-2-*, cpu-0-0-0, cpu-0-1-0 */
};
#define SENSOR_GROUPS           (sizeof(cpu_sensors) / sizeof(cpu_sensors[0]))

/* tsens2: gpuss-0..7 (thermal-sensors <&tsens2 1..8> in this phone's device tree), for the GPU's speed steps */
#define GPU_TSENS_PHYS          0x0c22a000UL
#define GPU_TSENS_FIRST         1
#define GPU_TSENS_LAST          8

static uint32_t mode;
static vm_offset_t tsens[SENSOR_GROUPS], gpu_tsens;
static struct {
	vm_offset_t base;
	bool usable, ours, per_core;
	uint32_t count, cores, now, limit, ceiling, boost, cool_ticks, changes;
	uint64_t low_since;
	struct epss_level level[EPSS_LUT_ROWS];
} dom[EPSS_DOMAINS];

static inline uint32_t
rd32(vm_offset_t a)
{
	return *(volatile uint32_t *)a;
}

static inline void
wr32(vm_offset_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
}

/* the hottest CPU sensor in tenths of a degree; false when none has a valid reading */
static bool
hottest(int32_t *tenths)
{
	static int32_t last[SENSOR_GROUPS][16];
	static uint64_t seen[SENSOR_GROUPS][16];
	uint64_t now = mach_absolute_time(), stale;
	int32_t best = -10000;
	bool any = false;

	nanoseconds_to_absolutetime(TSENS_STALE_MS * NSEC_PER_MSEC, &stale);
	for (uint32_t g = 0; g < SENSOR_GROUPS; g++) {
		if (tsens[g] == 0) {
			continue;
		}
		for (uint32_t s = cpu_sensors[g].first; s <= cpu_sensors[g].last; s++) {
			int32_t t;

			if (epss_tsens_reading(rd32(tsens[g] + 0xa0 + 4 * s), &t) && t > -400 && t < 1500) {
				last[g][s] = t;
				seen[g][s] = now;
			} else if (seen[g][s] == 0 || now - seen[g][s] > stale) {
				continue;       /* a valid bit clear for a moment follows the sensor's cycle, not its health */
			}
			t = last[g][s];
			any = true;
			best = t > best ? t : best;
		}
	}
	*tenths = best;
	return any;
}

/*
 * The hottest GPU sensor for adreno8's speed steps (annibale_gpu_temperature): on this phone the K90's
 * annibale_cpufreq.c, which kept them, never starts, so R4-R6 read nothing and held the GPU at 231 MHz.
 * Without a valid GPU reading the hottest CPU sensor stands in: the same die, and no cooler under load.
 */
bool
annibale_epss_gpu_temperature(int32_t *tenths)
{
	static int32_t last[16];
	static uint64_t seen[16];
	uint64_t now = mach_absolute_time(), stale;
	int32_t best = -10000;
	bool any = false;

	if (gpu_tsens != 0) {
		nanoseconds_to_absolutetime(TSENS_STALE_MS * NSEC_PER_MSEC, &stale);
		for (uint32_t s = GPU_TSENS_FIRST; s <= GPU_TSENS_LAST; s++) {
			int32_t t;

			if (epss_tsens_reading(rd32(gpu_tsens + 0xa0 + 4 * s), &t) && t > -400 && t < 1500) {
				last[s] = t;
				seen[s] = now;
			} else if (seen[s] == 0 || now - seen[s] > stale) {
				continue;
			}
			any = true;
			best = last[s] > best ? last[s] : best;
		}
	}
	if (any) {
		*tenths = best;
		return true;
	}
	return hottest(tenths);
}

static void
go(uint32_t d, uint32_t i)
{
	if (i == dom[d].now || i >= dom[d].count) {
		return;
	}
	for (uint32_t c = 0; c < (dom[d].per_core ? dom[d].cores : 1); c++) {
		wr32(dom[d].base + EPSS_REG_PERF_STATE + 4 * c, dom[d].level[i].row);
	}
	dom[d].now = i;
	dom[d].changes++;
}

static void
report(int32_t tenths, bool valid)
{
	printf("cpufreq: hottest CPU sensor %d.%d C%s, battery %d C;", tenths / 10, (tenths < 0 ? -tenths : tenths) % 10,
	    valid ? "" : " (no valid reading)", annibale_battery_temperature());
	for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
		if (!dom[d].usable) {
			continue;
		}
		uint32_t lval = rd32(dom[d].base + EPSS_REG_DOMAIN_STATE) & 0xff;

		printf(" domain %u%s: asks %u MHz, runs %u MHz, limit %u MHz, %u changes;", d, dom[d].ours ? "" : " (not ours)",
		    dom[d].level[dom[d].now].khz / 1000, lval * (EPSS_XO_HZ / 100000) / 10,
		    dom[d].level[dom[d].limit].khz / 1000, dom[d].changes);
		dom[d].changes = 0;
	}
	printf("\n");
}

static void
governor_thread(__unused void *arg, __unused wait_result_t wr)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[EPSS_CORES] = { 0 }, then = mach_absolute_time(), boost_abs, down_abs, report_at = 0;

	nanoseconds_to_absolutetime(BOOST_MS * NSEC_PER_MSEC, &boost_abs);
	nanoseconds_to_absolutetime(DOWN_MS * NSEC_PER_MSEC, &down_abs);
	for (unsigned int i = 0; i < topology->num_cpus && i < EPSS_CORES; i++) {
		ml_cpu_idle_time((int)i, &idle_before[i]);
	}
	for (;;) {
		uint32_t busy[EPSS_DOMAINS] = { 0 };
		uint64_t now, span, ns, touched;
		int32_t tenths, battery_c = annibale_battery_temperature();
		bool valid;

		delay_for_interval(TICK_MS, NSEC_PER_MSEC);
		now = mach_absolute_time();
		span = now - then;
		then = now;
		if (span == 0) {
			continue;
		}
		for (unsigned int i = 0; i < topology->num_cpus && i < EPSS_CORES; i++) {
			uint32_t core = (topology->cpus[i].phys_id >> 8) & 0xff, d;
			uint64_t idle = 0, idle_span;

			if (core >= EPSS_CORES || !ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			d = epss_core_domain[core];
			idle_span = idle - idle_before[i] < span ? idle - idle_before[i] : span;
			idle_before[i] = idle;
			uint32_t b = (uint32_t)((span - idle_span) * 1000 / span);

			busy[d] = b > busy[d] ? b : busy[d];
		}
		valid = hottest(&tenths);
		touched = annibale_cpufreq_touched();
		for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
			uint32_t want, floor = 0, cap;

			if (!dom[d].usable || !dom[d].ours) {
				continue;
			}
			dom[d].limit = epss_thermal_step(dom[d].limit, dom[d].count, tenths, valid, HOT_TENTHS, RELEASE_TENTHS,
			    CUT_TENTHS, RISE_TICKS, &dom[d].cool_ticks);
			cap = dom[d].limit < dom[d].ceiling ? dom[d].limit : dom[d].ceiling;
			if (battery_c >= BATT_HOT_C && battery_c < 120) {
				cap = 0;
			} else if (battery_c >= BATT_WARM_C && battery_c < 120 && cap > dom[d].boost) {
				cap = dom[d].boost;
			}
			if (mode == 2) {
				continue;
			}
			if (touched != 0 && now - touched < boost_abs) {
				floor = dom[d].boost;
			}
			want = mode == 3 ? cap : epss_want(dom[d].level, dom[d].count, dom[d].now, busy[d], BUSY_TARGET, floor, cap);
			if (want > cap) {
				want = cap;
			}
			if (want >= dom[d].now || dom[d].now > cap) {      /* faster at once; over the cap at once too */
				dom[d].low_since = 0;
				go(d, want);
			} else if (dom[d].low_since == 0) {
				dom[d].low_since = now;
			} else if (now - dom[d].low_since >= down_abs) {
				dom[d].low_since = 0;
				go(d, want);
			}
		}
		AnnibaleGPUIdleSpeed();
		absolutetime_to_nanoseconds(now - report_at, &ns);
		if (report_at == 0 || ns >= REPORT_MS * NSEC_PER_MSEC) {
			report_at = now;
			report(tenths, valid);
		}
	}
}

void
annibale_epss_init(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t ceiling_mhz = 0, with_boost = 0;
	thread_t thread;

	if (!annibale_platform_is_waffle() || !PE_parse_boot_argn("cpufreq", &mode, sizeof(mode)) || mode < 1 || mode > 3) {
		return;
	}
	PE_parse_boot_argn("cpufreq_mhz", &ceiling_mhz, sizeof(ceiling_mhz));
	PE_parse_boot_argn("cpufreq_boost", &with_boost, sizeof(with_boost));
	for (uint32_t g = 0; g < SENSOR_GROUPS; g++) {
		tsens[g] = ml_io_map(cpu_sensors[g].phys, 0x200);
	}
	gpu_tsens = ml_io_map(GPU_TSENS_PHYS, 0x200);
	for (uint32_t c = 0; c < EPSS_CORES; c++) {
		dom[epss_core_domain[c]].cores++;
	}
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		uint32_t core = (topology->cpus[i].phys_id >> 8) & 0xff;

		if (core < EPSS_CORES) {
			dom[epss_core_domain[core]].ours = true;
		}
	}
	for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
		uint32_t freq[EPSS_LUT_ROWS], volt[EPSS_LUT_ROWS], row;

		dom[d].base = ml_io_map(EPSS_PHYS(d), 0x1000);
		if (dom[d].base == 0 || !(rd32(dom[d].base + EPSS_REG_ENABLE) & 1)) {
			printf("cpufreq: domain %u: the clock hardware does not run it\n", d);
			continue;
		}
		for (uint32_t i = 0; i < EPSS_LUT_ROWS; i++) {
			freq[i] = rd32(dom[d].base + EPSS_REG_FREQ_LUT + 4 * i);
			volt[i] = rd32(dom[d].base + EPSS_REG_VOLT_LUT + 4 * i);
		}
		dom[d].count = epss_parse_lut(freq, volt, with_boost != 0, dom[d].level);
		if (dom[d].count < 2) {
			printf("cpufreq: domain %u: a frequency table of %u levels, nothing to choose from\n", d, dom[d].count);
			continue;
		}
		dom[d].usable = true;
		dom[d].per_core = (rd32(dom[d].base + EPSS_REG_DCVS_CTRL) & 1) != 0;
		row = rd32(dom[d].base + EPSS_REG_PERF_STATE);
		dom[d].now = 0;
		for (uint32_t i = 0; i < dom[d].count; i++) {
			if (dom[d].level[i].row <= row) {
				dom[d].now = i;
			}
		}
		dom[d].limit = dom[d].count - 1;
		dom[d].ceiling = ceiling_mhz ? epss_level_of_khz(dom[d].level, dom[d].count, ceiling_mhz * 1000) : dom[d].count - 1;
		dom[d].boost = epss_level_at_least(dom[d].level, dom[d].count, BOOST_MHZ * 1000);
		if (dom[d].boost > dom[d].ceiling) {
			dom[d].boost = dom[d].ceiling;
		}
		printf("cpufreq: domain %u%s%s: %u levels, %u..%u MHz, at %u MHz (row %u), boost %u MHz, ceiling %u MHz\n", d,
		    dom[d].ours ? "" : " (no core of ours)", dom[d].per_core ? ", per-core requests" : "", dom[d].count,
		    dom[d].level[0].khz / 1000, dom[d].level[dom[d].count - 1].khz / 1000, dom[d].level[dom[d].now].khz / 1000,
		    row, dom[d].level[dom[d].boost].khz / 1000, dom[d].level[dom[d].ceiling].khz / 1000);
	}
	if (kernel_thread_start(governor_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
