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
#include <sys/sysctl.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);
extern bool adreno8_gpu_gaming_hint(void);

#include "annibale_epss_proto.h"

#define EPSS_PHYS(d)            (0x17d91000UL + 0x1000UL * (d))
#define EPSS_REG_DCVS_CTRL_BC   0x0bc   /* Linux epss_soc_data.reg_dcvs_ctrl (SM8650 per-core DCVS bit 0) */
#define EPSS_DOM_LITTLE         0u      /* cores 0-1: Cortex-A520 */
#define EPSS_DOM_GOLD_PLUS      1u      /* cores 5-6: Cortex-A720+ */
#define EPSS_DOM_PRIME          2u      /* core 7:    Cortex-X4 */
#define EPSS_DOM_GOLD           3u      /* cores 2-4: Cortex-A720 */

#define TICK_MS                 15
#define DAILY_IDLE_TICK_MS      24      /* adaptive screen-on stillness coalescing (woken <1ms on touch/work hint) */
#define DAILY_IDLE_ENTER_TICKS  34      /* ~510 ms sustained stillness before coalescing periodic wakes */
#define DAILY_IDLE_BUSY_MAX     100     /* max busy permille across all domains to stay in coalesced idle */
#define DAILY_BURST_BUSY        800     /* >=80% core saturation at low OPP jumps straight to daily_boost */
#define DARK_TICK_MS            150     /* waffle screen-off polling coalesce */
#define DAILY_DOWN_MS           140     /* responsive drop to efficient clocks after daily bursts */
#define GAMING_DOWN_MS          400     /* steady frequency floor during sustained gaming */
#define BOOST_MS                600     /* gaming touch hold */
#define DAILY_BOOST_MS          300     /* crisp daily touch hold without long high-voltage tail */
#define BOOST_MHZ               2800    /* gaming/peak boost target */
#define DAILY_BOOST_LITTLE_MHZ  1689    /* SM8650 A520 perf/W sweet spot */
#define DAILY_BOOST_GOLD_MHZ    2150    /* SM8650 A720 smooth 120 Hz UI boost */
#define DAILY_BOOST_GOLD_PLUS_MHZ 2380  /* SM8650 A720+ interactive boost */
#define DAILY_BOOST_PRIME_MHZ   2265    /* SM8650 Cortex-X4 efficient boost (ramps to 3302 on load) */
#define DAILY_ECO_BUSY_TARGET   720     /* eco profile (cpufreq_profile=3): bias toward lower OPPs */
#define WI_HINT_GAP_MS          8u
#define WI_HINT_MAX_AGE_MS      40u
#define WI_HINT_MAX_HOLD_MS     18u
#define WI_HINT_RUN_GAP_MS      50u
#define DAILY_BUSY_LITTLE       600     /* A520 responsive to UI/background bursts */
#define DAILY_BUSY_BIG          600     /* A720/X4 ramp smoothly on foreground/app-switch */
#define GAMING_BUSY_TARGET      550     /* faster ramp-up for frame-pacing stability */
#define GAMING_ENTER_TICKS      45      /* 0.68 s sustained GPU or CPU load -> Gaming */
#define GAMING_EXIT_TICKS       200     /* 3.0 s low load -> back to Daily */
#define GAMING_FLOOR_LITTLE_MHZ 900
#define GAMING_FLOOR_GOLD_MHZ   1500
#define GAMING_FLOOR_PRIME_MHZ  1700
#define BATT_WARM_LITTLE_MHZ    1900
#define BATT_WARM_BIG_MHZ       2400
#define BATT_WARM_PRIME_MHZ     2400
#define REPORT_MS               30000
#define PRIME_HOT_TENTHS        800     /* progressive Stage 1: gentle big/prime trim at 80 C (release < 75 C) */
#define PRIME_RELEASE_TENTHS    750
#define PRIME_STEP_TICKS        5       /* 75 ms per gentle step down on big/prime */
#define HOT_TENTHS              860     /* progressive Stage 2: trim all domains below gaming_floor & exit Gaming at 86 C */
#define RELEASE_TENTHS          800
#define CUT_TENTHS              950     /* progressive Stage 3: critical cut at 95 C */
#define RISE_TICKS              10
#define TSENS_STALE_MS          200
#define BATT_WARM_C             44      /* 44..46 C (release < 42 C): gentle ~2.4 GHz trim (allows 40-42 C USB charging) */
#define BATT_WARM_REL_C         42
#define BATT_HOT_C              47      /* >= 47 C (release < 45 C): cap at gaming_floor & exit Gaming */
#define BATT_HOT_REL_C          45
#define BATT_CRIT_C             50      /* >= 50 C (release < 48 C): critical cap at minimum clock */
#define BATT_CRIT_REL_C         48
#define BATT_TEMP_MIN_VALID_C   (-100)  /* sentinel -273 C before QBG/ADSP reports first valid reading */
#define BATT_TEMP_MAX_VALID_C   120

static inline bool
batt_temp_valid(int32_t battery_c)
{
	return battery_c > BATT_TEMP_MIN_VALID_C && battery_c < BATT_TEMP_MAX_VALID_C;
}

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

static uint32_t mode, profile_override;         /* cpufreq_profile: 0=auto, 1=daily, 2=gaming, 3=eco */
static bool gaming_mode, epss_governing;
static uint32_t epss_touch_event;
static bool epss_events_enabled;       /* boot-arg only; defaults to legacy cadence */
static struct epss_hint_state epss_hints;
static uint64_t epss_hint_gap_abs, epss_hint_age_abs, epss_hint_hold_abs, epss_hint_run_gap_abs;
static uint64_t epss_hints_accepted, epss_early_wakes, epss_early_lifts, epss_hint_thermal_skips;

static int
epss_perf_gaming_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	uint32_t v = __atomic_load_n(&gaming_mode, __ATOMIC_RELAXED) ? 1u : 0u;
	return SYSCTL_OUT(req, &v, sizeof(v));
}

SYSCTL_DECL(_kern_annibale);
SYSCTL_UINT(_kern_annibale, OID_AUTO, perf_profile, CTLFLAG_RW | CTLFLAG_LOCKED,
    &profile_override, 0, "OnePlus 12 EPSS profile: 0=auto, 1=daily, 2=gaming, 3=eco");
SYSCTL_PROC(_kern_annibale, OID_AUTO, perf_gaming, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, epss_perf_gaming_sysctl, "IU", "OnePlus 12 adaptive Gaming mode active");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, epss_hints_accepted, CTLFLAG_RD | CTLFLAG_LOCKED,
    &epss_hints_accepted, "accepted Waffle deadline hints");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, epss_early_wakes, CTLFLAG_RD | CTLFLAG_LOCKED,
    &epss_early_wakes, "Waffle governor wakeups before its periodic sample");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, epss_early_lifts, CTLFLAG_RD | CTLFLAG_LOCKED,
    &epss_early_lifts, "deadline/touch domain lifts before the periodic sample");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, epss_hint_thermal_skips, CTLFLAG_RD | CTLFLAG_LOCKED,
    &epss_hint_thermal_skips, "early hint lifts withheld for missing or warm thermal readings");

void annibale_epss_touch_wakeup(void);
void annibale_epss_work_hint(uint32_t kind, uint64_t start, uint64_t deadline);

void
annibale_epss_touch_wakeup(void)
{
	if (__atomic_load_n(&epss_governing, __ATOMIC_ACQUIRE)) {
		if (epss_events_enabled) epss_hint_signal(&epss_hints);
		thread_wakeup((event_t)&epss_touch_event);
	}
}

/* Only the validated work_interval syscall path calls this. Never write
 * PERF_STATE or acquire sensor/thermal locks from a producer callback. */
void
annibale_epss_work_hint(uint32_t kind, uint64_t start, uint64_t deadline)
{
	if (!__atomic_load_n(&epss_governing, __ATOMIC_ACQUIRE) ||
	    !epss_events_enabled || kind == 2u /* HID already has touch wake */ ||
	    annibale_display_is_off()) return;
	uint64_t now = mach_absolute_time();
	if (epss_hint_frame_run(&epss_hints, kind, now, start, deadline,
	    epss_hint_age_abs, epss_hint_hold_abs, epss_hint_run_gap_abs) &&
	    epss_hint_request(&epss_hints, now, start, deadline,
	    epss_hint_age_abs, epss_hint_hold_abs, epss_hint_gap_abs)) {
		__atomic_add_fetch(&epss_hints_accepted, 1, __ATOMIC_RELAXED);
		thread_wakeup((event_t)&epss_touch_event);
	}
}
static vm_offset_t tsens[SENSOR_GROUPS], gpu_tsens;
static struct {
	vm_offset_t base;
	bool usable, ours, per_core;
	uint32_t count, cores, now, limit, ceiling, boost, daily_boost, gaming_floor, batt_warm_cap, cool_ticks, warm_ticks, changes;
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

/* Atomic TSENS reading cache: packs (timestamp_48b << 16) | (uint16_t)(tenths + 2000) to avoid races. */
static inline bool
epss_tsens_sample_atomic(uint64_t *slot, vm_offset_t reg_addr, uint64_t now, uint64_t stale, int32_t *out, bool *fresh)
{
	int32_t t;
	if (fresh) *fresh = false;
	if (epss_tsens_reading(rd32(reg_addr), &t) && t > -400 && t < 1500) {
		uint64_t packed = ((now & 0xffffffffffffULL) << 16) | (uint64_t)(uint16_t)(t + 2000);
		__atomic_store_n(slot, packed, __ATOMIC_RELEASE);
		*out = t;
		if (fresh) *fresh = true;
		return true;
	}
	uint64_t prev = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
	if (prev == 0) {
		return false;
	}
	uint64_t prev_t = prev >> 16;
	uint64_t age = (now - prev_t) & 0xffffffffffffULL;
	if (age > stale) {
		return false;
	}
	*out = (int32_t)(uint16_t)(prev & 0xffffu) - 2000;
	return true;
}

/* the hottest CPU sensor in tenths of a degree; false when none has a valid reading */
static bool
hottest(int32_t *tenths, bool *all_fresh)
{
	static uint64_t cache[SENSOR_GROUPS][16];
	uint64_t now = mach_absolute_time(), stale;
	int32_t best = -10000;
	bool any = false, fresh_all = true;

	nanoseconds_to_absolutetime(TSENS_STALE_MS * NSEC_PER_MSEC, &stale);
	for (uint32_t g = 0; g < SENSOR_GROUPS; g++) {
		if (tsens[g] == 0) {
			fresh_all = false;
			continue;
		}
		for (uint32_t s = cpu_sensors[g].first; s <= cpu_sensors[g].last; s++) {
			int32_t t;
			bool fresh;
			if (!epss_tsens_sample_atomic(&cache[g][s], tsens[g] + 0xa0 + 4 * s, now, stale, &t, &fresh)) {
				fresh_all = false;
				continue;
			}
			fresh_all = fresh_all && fresh;
			any = true;
			best = t > best ? t : best;
		}
	}
	*tenths = best;
	if (all_fresh) *all_fresh = any && fresh_all;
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
	static uint64_t cache[16];
	uint64_t now = mach_absolute_time(), stale;
	int32_t best = -10000;
	bool any = false;

	if (gpu_tsens != 0) {
		nanoseconds_to_absolutetime(TSENS_STALE_MS * NSEC_PER_MSEC, &stale);
		for (uint32_t s = GPU_TSENS_FIRST; s <= GPU_TSENS_LAST; s++) {
			int32_t t;
			if (!epss_tsens_sample_atomic(&cache[s], gpu_tsens + 0xa0 + 4 * s, now, stale, &t, NULL)) {
				continue;
			}
			any = true;
			best = t > best ? t : best;
		}
	}
	if (any) {
		*tenths = best;
		return true;
	}
	return hottest(tenths, NULL);
}

static void
go(uint32_t d, uint32_t i)
{
	if (i == dom[d].now || i >= dom[d].count) {
		return;
	}
	/* Write every core's PERF_STATE slot (0x320 + 4*c) in the domain: SM8650 EPSS exposes
	 * per-core DCVS control at 0x0bc (and/or 0x0b0) and per-core desired-state registers
	 * for all cores in the domain. Writing only +0 left cores 1..2 of Domain 3 at row 0 (499 MHz). */
	uint32_t slots = dom[d].cores > 0 ? dom[d].cores : 1;
	for (uint32_t c = 0; c < slots; c++) {
		wr32(dom[d].base + EPSS_REG_PERF_STATE + 4 * c, dom[d].level[i].row);
	}
	dom[d].now = i;
	dom[d].changes++;
}

static void
report(int32_t tenths, bool valid)
{
	int32_t battery_c = annibale_battery_temperature();

	if (annibale_platform_is_waffle() && !batt_temp_valid(battery_c)) {
		printf("cpufreq: [%s] hottest CPU sensor %d.%d C%s, battery n/a;", gaming_mode ? "Gaming" : "Daily",
		    tenths / 10, (tenths < 0 ? -tenths : tenths) % 10,
		    valid ? "" : " (no valid reading)");
	} else {
		printf("cpufreq: [%s] hottest CPU sensor %d.%d C%s, battery %d C;", gaming_mode ? "Gaming" : "Daily",
		    tenths / 10, (tenths < 0 ? -tenths : tenths) % 10,
		    valid ? "" : " (no valid reading)", battery_c);
	}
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

static bool
epss_urgent_allowed(bool dark, bool valid, int32_t tenths, int32_t battery_c,
    bool battery_latched)
{
	return !dark && valid && tenths < PRIME_RELEASE_TENTHS &&
	    batt_temp_valid(battery_c) && battery_c < BATT_WARM_REL_C && !battery_latched;
}

static void
epss_urgent_lift(void)
{
	uint32_t prof = __atomic_load_n(&profile_override, __ATOMIC_RELAXED);
	bool eco = (prof == 3u);
	bool use_daily = !__atomic_load_n(&gaming_mode, __ATOMIC_RELAXED);
	for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
		if (!dom[d].usable || !dom[d].ours) continue;
		uint32_t b_lvl = (use_daily && dom[d].daily_boost != 0) ? dom[d].daily_boost : dom[d].boost;
		uint32_t cap = dom[d].ceiling;
		if (eco && dom[d].batt_warm_cap < cap) {
			cap = dom[d].batt_warm_cap;
		}
		uint32_t target = epss_hint_lift(dom[d].count, dom[d].now,
		    b_lvl, dom[d].limit, cap, true);
		if (target != dom[d].now) {
			dom[d].low_since = 0;
			go(d, target);
			__atomic_add_fetch(&epss_early_lifts, 1, __ATOMIC_RELAXED);
		}
	}
}

static void
governor_thread(__unused void *arg, __unused wait_result_t wr)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[EPSS_CORES] = { 0 }, then = mach_absolute_time();
	uint64_t boost_abs, daily_boost_abs, daily_down_abs, gaming_down_abs, report_at = 0;
	uint32_t gaming_hi_ticks = 0, gaming_lo_ticks = 0, idle_streak = 0;
	bool batt_crit = false, batt_hot = false, batt_warm = false;
	bool prior_dark = annibale_display_is_off();
	uint64_t tick_abs, idle_tick_abs, dark_tick_abs;
	nanoseconds_to_absolutetime(TICK_MS * NSEC_PER_MSEC, &tick_abs);
	nanoseconds_to_absolutetime(DAILY_IDLE_TICK_MS * NSEC_PER_MSEC, &idle_tick_abs);
	nanoseconds_to_absolutetime(DARK_TICK_MS * NSEC_PER_MSEC, &dark_tick_abs);
	uint64_t next_period = epss_next_period(then, prior_dark ? dark_tick_abs : tick_abs);

	nanoseconds_to_absolutetime(BOOST_MS * NSEC_PER_MSEC, &boost_abs);
	nanoseconds_to_absolutetime(DAILY_BOOST_MS * NSEC_PER_MSEC, &daily_boost_abs);
	nanoseconds_to_absolutetime(DAILY_DOWN_MS * NSEC_PER_MSEC, &daily_down_abs);
	nanoseconds_to_absolutetime(GAMING_DOWN_MS * NSEC_PER_MSEC, &gaming_down_abs);
	for (unsigned int i = 0; i < topology->num_cpus && i < EPSS_CORES; i++) {
		ml_cpu_idle_time((int)i, &idle_before[i]);
	}
	nanoseconds_to_absolutetime(WI_HINT_GAP_MS * NSEC_PER_MSEC, &epss_hint_gap_abs);
	nanoseconds_to_absolutetime(WI_HINT_MAX_AGE_MS * NSEC_PER_MSEC, &epss_hint_age_abs);
	nanoseconds_to_absolutetime(WI_HINT_MAX_HOLD_MS * NSEC_PER_MSEC, &epss_hint_hold_abs);
	nanoseconds_to_absolutetime(WI_HINT_RUN_GAP_MS * NSEC_PER_MSEC, &epss_hint_run_gap_abs);
	__atomic_store_n(&epss_governing, true, __ATOMIC_RELEASE);
	for (;;) {
		uint32_t busy[EPSS_DOMAINS] = { 0 }, active_domains = 0;
		uint64_t now, span, ns, touched, down_abs;
		int32_t tenths, battery_c;
		bool valid, all_fresh, high_demand, dark;

		dark = annibale_platform_is_waffle() && annibale_display_is_off();
		if (epss_events_enabled) {
			/* Arm then test: a producer before registration leaves a
			 * pending bit; a producer after registration wakes us.
			 * The fixed deadline is the independent recovery path. */
			assert_wait_deadline((event_t)&epss_touch_event, THREAD_UNINT, next_period);
			if (epss_hint_pending(&epss_hints)) clear_wait(current_thread(), THREAD_AWAKENED);
			else thread_block(THREAD_CONTINUE_NULL);
			(void)epss_hint_consume(&epss_hints);
		} else {
			assert_wait_timeout((event_t)&epss_touch_event, THREAD_UNINT,
			    dark ? DARK_TICK_MS : TICK_MS, NSEC_PER_MSEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
		dark = annibale_platform_is_waffle() && annibale_display_is_off();
		now = mach_absolute_time();
		battery_c = annibale_battery_temperature(); /* sample after waking */
		if (epss_events_enabled) {
			if (!epss_period_due(now, next_period, dark, prior_dark)) {
				__atomic_add_fetch(&epss_early_wakes, 1, __ATOMIC_RELAXED);
				idle_streak = 0;
				touched = dark ? 0 : annibale_cpufreq_touched();
				uint64_t cur_boost_abs = gaming_mode ? boost_abs : daily_boost_abs;
				bool touch_active = touched && now >= touched && now - touched < cur_boost_abs;
				if (!dark && (touch_active || epss_hint_active(&epss_hints, now))) {
					valid = hottest(&tenths, &all_fresh);
					if (epss_urgent_allowed(dark, valid && all_fresh, tenths, battery_c,
					    batt_crit || batt_hot || batt_warm)) {
						epss_urgent_lift();
					} else {
						__atomic_add_fetch(&epss_hint_thermal_skips, 1, __ATOMIC_RELAXED);
					}
				}
				/* No accounting, cap release, warm/hot tick, or timing
				 * reset on an advisory early wake. */
				continue;
			}
			prior_dark = dark;
			uint64_t step_period = dark ? dark_tick_abs :
			    (!gaming_mode && idle_streak >= DAILY_IDLE_ENTER_TICKS ? idle_tick_abs : tick_abs);
			next_period = epss_next_period(now, step_period);
		}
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
		for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
			if (busy[d] >= 650) {
				active_domains++;
			}
		}
		valid = hottest(&tenths, &all_fresh);
		touched = dark ? 0 : annibale_cpufreq_touched();
		/* Smooth battery thermal hysteresis matching GPU:
		 *  - < 44 C: no cap (allows 40-42 C normal USB charging)
		 *  - 44..46 C (release < 42 C): gentle ~2.4 GHz trim
		 *  - 47..49 C (release < 45 C): gaming_floor & exit Gaming
		 *  - >= 50 C (release < 48 C): critical minimum clock */
		if (!batt_temp_valid(battery_c)) {
			/* Uninitialized (-273 C before QBG/ADSP) is treated as safe/unavailable rather than hot. */
			if (battery_c <= BATT_TEMP_MIN_VALID_C) {
				batt_crit = false;
				batt_hot = false;
				batt_warm = false;
			}
		} else {
			if (battery_c >= BATT_CRIT_C) {
				batt_crit = true;
			} else if (battery_c < BATT_CRIT_REL_C) {
				batt_crit = false;
			}
			if (battery_c >= BATT_HOT_C) {
				batt_hot = true;
			} else if (battery_c < BATT_HOT_REL_C) {
				batt_hot = false;
			}
			if (battery_c >= BATT_WARM_C) {
				batt_warm = true;
			} else if (battery_c < BATT_WARM_REL_C) {
				batt_warm = false;
			}
		}
		/* Adaptive Daily vs Gaming vs Eco mode detector with hysteresis & thermal exit */
		uint32_t prof = __atomic_load_n(&profile_override, __ATOMIC_RELAXED);
		bool eco_mode = (prof == 3u);
		bool thermal_exit = !valid || tenths >= HOT_TENTHS || batt_hot || batt_crit;
		if (dark) {
			if (gaming_mode) {
				__atomic_store_n(&gaming_mode, false, __ATOMIC_RELAXED);
				printf("cpufreq: screen off -> Daily\n");
			}
			gaming_hi_ticks = 0;
			gaming_lo_ticks = 0;
		} else if (prof == 1u || eco_mode) {
			__atomic_store_n(&gaming_mode, false, __ATOMIC_RELAXED);
			gaming_hi_ticks = 0;
			gaming_lo_ticks = 0;
		} else if (thermal_exit) {
			if (gaming_mode) {
				__atomic_store_n(&gaming_mode, false, __ATOMIC_RELAXED);
				if (batt_temp_valid(battery_c)) {
					printf("cpufreq: thermal (%d.%d C, batt %d C) Gaming -> Daily\n",
					    tenths / 10, (tenths < 0 ? -tenths : tenths) % 10, battery_c);
				} else {
					printf("cpufreq: thermal (%d.%d C) Gaming -> Daily\n",
					    tenths / 10, (tenths < 0 ? -tenths : tenths) % 10);
				}
			}
			gaming_hi_ticks = 0;
			gaming_lo_ticks = 0;
		} else if (prof == 2u) {
			__atomic_store_n(&gaming_mode, true, __ATOMIC_RELAXED);
		} else {
			high_demand = adreno8_gpu_gaming_hint() ||
			    busy[EPSS_DOM_PRIME] >= 750 || busy[EPSS_DOM_GOLD_PLUS] >= 750 ||
			    busy[EPSS_DOM_GOLD] >= 750 || active_domains >= 2;
			if (high_demand) {
				gaming_lo_ticks = 0;
				if (!gaming_mode && ++gaming_hi_ticks >= GAMING_ENTER_TICKS) {
					__atomic_store_n(&gaming_mode, true, __ATOMIC_RELAXED);
					gaming_hi_ticks = 0;
					printf("cpufreq: adaptive profile Daily -> Gaming\n");
				}
			} else {
				gaming_hi_ticks = 0;
				if (gaming_mode && ++gaming_lo_ticks >= GAMING_EXIT_TICKS) {
					__atomic_store_n(&gaming_mode, false, __ATOMIC_RELAXED);
					gaming_lo_ticks = 0;
					printf("cpufreq: adaptive profile Gaming -> Daily\n");
				}
			}
		}
		uint32_t max_busy = 0;
		for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
			if (busy[d] > max_busy) max_busy = busy[d];
		}
		uint64_t cur_boost_abs = gaming_mode ? boost_abs : daily_boost_abs;
		bool touch_window = touched != 0 && now >= touched && now - touched < cur_boost_abs;
		bool hint_window = epss_events_enabled && epss_hint_active(&epss_hints, now);
		if (!dark && !gaming_mode && gaming_hi_ticks == 0 && !touch_window && !hint_window && max_busy < DAILY_IDLE_BUSY_MAX) {
			if (idle_streak < DAILY_IDLE_ENTER_TICKS) {
				idle_streak++;
			}
		} else {
			idle_streak = 0;
		}
		down_abs = gaming_mode ? gaming_down_abs : daily_down_abs;
		for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
			uint32_t want, floor = 0, cap, target;

			if (!dom[d].usable || !dom[d].ours) {
				continue;
			}
			/*
			 * Progressive thermal throttling:
			 *  - Stage 1 (80..85.9 C, release < 75 C): gently trim big/prime domains (1=A720+, 2=X4,
			 *    3=A720) together down to gaming_floor. On SM8650, Domain 2 (Cortex-X4) shares the APC1
			 *    rail with Domains 1/3, so trimming them together keeps hardware runs frequency aligned.
			 *  - Stage 2 (>= 86 C, release < 80 C): step down all domains, allowing trim below
			 *    gaming_floor (Gaming mode also exited above).
			 *  - Stage 3 (>= 95 C / invalid): immediate cut to level 0 on all domains.
			 */
			if (d != EPSS_DOM_LITTLE && valid && tenths >= PRIME_HOT_TENTHS && tenths < HOT_TENTHS) {
				dom[d].cool_ticks = 0;
				if (++dom[d].warm_ticks >= PRIME_STEP_TICKS) {
					dom[d].warm_ticks = 0;
					if (dom[d].limit > dom[d].gaming_floor) {
						dom[d].limit--;
					}
				}
			} else {
				dom[d].warm_ticks = 0;
				int32_t rel = (d != EPSS_DOM_LITTLE) ? PRIME_RELEASE_TENTHS : RELEASE_TENTHS;
				dom[d].limit = epss_thermal_step(dom[d].limit, dom[d].count, tenths, valid, HOT_TENTHS, rel,
				    CUT_TENTHS, RISE_TICKS, &dom[d].cool_ticks);
			}
			cap = dom[d].limit < dom[d].ceiling ? dom[d].limit : dom[d].ceiling;
			if (batt_crit) {
				cap = 0;
			} else if (batt_hot && cap > dom[d].gaming_floor) {
				cap = dom[d].gaming_floor;
			} else if ((batt_warm || eco_mode) && cap > dom[d].batt_warm_cap) {
				cap = dom[d].batt_warm_cap;
			}
			if (mode == 2) {
				continue;
			}
			if (gaming_mode) {
				floor = dom[d].gaming_floor;
				target = GAMING_BUSY_TARGET;
			} else if (eco_mode) {
				target = DAILY_ECO_BUSY_TARGET;
			} else {
				target = (d == EPSS_DOM_LITTLE) ? DAILY_BUSY_LITTLE : DAILY_BUSY_BIG;
			}
			uint32_t eff_boost = (!gaming_mode && dom[d].daily_boost != 0) ? dom[d].daily_boost : dom[d].boost;
			if (touch_window && eff_boost > floor) {
				floor = eff_boost;
			}
			/* Avoid multi-tick multiplicative crawl from 480 MHz on sudden non-touch bursts
			 * (app launch, scroll momentum, single-core spikes): jump straight to daily_boost
			 * when a core saturates >=80% while thermally cool and not in Eco mode. */
			if (!dark && !eco_mode && valid && tenths < HOT_TENTHS && !batt_hot && !batt_crit &&
			    busy[d] >= DAILY_BURST_BUSY && eff_boost > floor) {
				floor = eff_boost;
			}
			if (hint_window &&
			    epss_urgent_allowed(dark, valid && all_fresh, tenths, battery_c,
			    batt_crit || batt_hot || batt_warm) && eff_boost > floor) {
				floor = eff_boost;
			}
			want = mode == 3 ? cap : epss_want(dom[d].level, dom[d].count, dom[d].now, busy[d], target, floor, cap);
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
	uint32_t ceiling_mhz = 0, with_boost = 1, work_events = 0;
	thread_t thread;

	if (!annibale_platform_is_waffle() || !PE_parse_boot_argn("cpufreq", &mode, sizeof(mode)) || mode < 1 || mode > 3) {
		return;
	}
	PE_parse_boot_argn("cpufreq_mhz", &ceiling_mhz, sizeof(ceiling_mhz));
	PE_parse_boot_argn("cpufreq_boost", &with_boost, sizeof(with_boost));
	PE_parse_boot_argn("cpufreq_profile", &profile_override, sizeof(profile_override));
	PE_parse_boot_argn("waffle_epss_events", &work_events, sizeof(work_events));
	epss_events_enabled = mode == 1 && work_events == 1;
	if (epss_events_enabled) printf("cpufreq: opt-in bounded work-interval wakes\n");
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
		uint32_t dcvs_b0 = rd32(dom[d].base + EPSS_REG_DCVS_CTRL);
		uint32_t dcvs_bc = rd32(dom[d].base + EPSS_REG_DCVS_CTRL_BC);
		dom[d].per_core = ((dcvs_b0 | dcvs_bc) & 1u) != 0;
		row = rd32(dom[d].base + EPSS_REG_PERF_STATE);
		dom[d].now = 0;
		for (uint32_t i = 0; i < dom[d].count; i++) {
			if (dom[d].level[i].row <= row) {
				dom[d].now = i;
			}
		}
		if (dom[d].ours && mode != 2) {
			/* Synchronize all per-core PERF_STATE slots in this domain at init so no core
			 * starts stuck at row 0 (e.g. Domain 3 cores 2-4 reporting 499 MHz). */
			uint32_t slots = dom[d].cores > 0 ? dom[d].cores : 1;
			for (uint32_t c = 0; c < slots; c++) {
				wr32(dom[d].base + EPSS_REG_PERF_STATE + 4 * c, dom[d].level[dom[d].now].row);
			}
		}
		dom[d].limit = dom[d].count - 1;
		dom[d].ceiling = ceiling_mhz ? epss_level_of_khz(dom[d].level, dom[d].count, ceiling_mhz * 1000) : dom[d].count - 1;
		dom[d].boost = epss_level_at_least(dom[d].level, dom[d].count, BOOST_MHZ * 1000);
		if (dom[d].boost > dom[d].ceiling) {
			dom[d].boost = dom[d].ceiling;
		}
		{
			uint32_t dboost_mhz = (d == EPSS_DOM_LITTLE) ? DAILY_BOOST_LITTLE_MHZ :
			    (d == EPSS_DOM_GOLD_PLUS) ? DAILY_BOOST_GOLD_PLUS_MHZ :
			    (d == EPSS_DOM_PRIME) ? DAILY_BOOST_PRIME_MHZ : DAILY_BOOST_GOLD_MHZ;
			dom[d].daily_boost = epss_level_at_least(dom[d].level, dom[d].count, dboost_mhz * 1000);
			if (dom[d].daily_boost > dom[d].boost) {
				dom[d].daily_boost = dom[d].boost;
			}
		}
		{
			uint32_t gfloor_mhz = (d == EPSS_DOM_LITTLE) ? GAMING_FLOOR_LITTLE_MHZ :
			    (d == EPSS_DOM_PRIME) ? GAMING_FLOOR_PRIME_MHZ : GAMING_FLOOR_GOLD_MHZ;
			dom[d].gaming_floor = epss_level_at_least(dom[d].level, dom[d].count, gfloor_mhz * 1000);
			if (dom[d].gaming_floor > dom[d].ceiling) {
				dom[d].gaming_floor = dom[d].ceiling;
			}
			uint32_t warm_mhz = (d == EPSS_DOM_LITTLE) ? BATT_WARM_LITTLE_MHZ :
			    (d == EPSS_DOM_PRIME) ? BATT_WARM_PRIME_MHZ : BATT_WARM_BIG_MHZ;
			dom[d].batt_warm_cap = epss_level_of_khz(dom[d].level, dom[d].count, warm_mhz * 1000);
			if (dom[d].batt_warm_cap < dom[d].gaming_floor) {
				dom[d].batt_warm_cap = dom[d].gaming_floor;
			}
			if (dom[d].batt_warm_cap > dom[d].ceiling) {
				dom[d].batt_warm_cap = dom[d].ceiling;
			}
		}
		printf("cpufreq: domain %u%s%s: %u levels, %u..%u MHz, at %u MHz (row %u, dcvs 0xb0=%#x 0xbc=%#x, cores %u), boost %u MHz, warmcap %u MHz, gfloor %u MHz, ceiling %u MHz\n", d,
		    dom[d].ours ? "" : " (no core of ours)", dom[d].per_core ? ", per-core requests" : "", dom[d].count,
		    dom[d].level[0].khz / 1000, dom[d].level[dom[d].count - 1].khz / 1000, dom[d].level[dom[d].now].khz / 1000,
		    row, dcvs_b0, dcvs_bc, dom[d].cores, dom[d].level[dom[d].boost].khz / 1000,
		    dom[d].level[dom[d].batt_warm_cap].khz / 1000, dom[d].level[dom[d].gaming_floor].khz / 1000,
		    dom[d].level[dom[d].ceiling].khz / 1000);
	}
	if (kernel_thread_start(governor_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
