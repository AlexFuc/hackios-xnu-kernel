#!/usr/bin/env python3
"""Host ASan/UBSan test of Phase 5A adaptive CPU/GPU scheduling, power-saving, and stability fixes."""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
EPSS_C = ROOT / "xnu/files/bsd/dev/annibale/annibale_epss.c"
EPSS_DIR = EPSS_C.parent
BOOT_DEF = ROOT / "xnu/files/pexpert/gen/waffle_boot_defaults.h"
ADRENO_C = ROOT / "xnu/files/bsd/dev/adreno8/adreno8.c"
ADRENO_HFI = ROOT / "xnu/files/bsd/dev/adreno8/adreno8_hfi.c"
GPU_MEM = ROOT / "xnu/files/iokit/Kernel/AnnibaleGPUMemory.inc"
ADSP_C = ROOT / "xnu/files/bsd/dev/annibale/annibale_adsp.c"
SURF_STATS = ROOT / "xnu/files/iokit/Kernel/MiniIOSurfaceStats.inc"


def extract_fn(source: str, name: str, kind: str) -> str:
    a = source.index("\n" + name + "(") + 1
    b = source.index("{", a)
    depth, i = 1, b + 1
    while depth:
        depth += (source[i] == "{") - (source[i] == "}")
        i += 1
    return kind + "\n" + source[a:i] + "\n"


def check_static_contracts() -> None:
    bd = BOOT_DEF.read_text(encoding="utf-8")
    assert "waffle_epss_events=1" in bd, "waffle_epss_events=1 missing from WAFFLE_BOOT_DEFAULTS"

    adreno_c = ADRENO_C.read_text(encoding="utf-8")
    assert "adreno8_touch_ms = 320;" in adreno_c, "A750 crisp touch hold missing in adreno8.c"

    hfi = ADRENO_HFI.read_text(encoding="utf-8")
    assert "(adreno8_gen7 ? 500000000ull : 1000000000ull)" in hfi
    assert "__atomic_load_n(&speed_last_permille, __ATOMIC_ACQUIRE)" in hfi
    assert "__atomic_store_n(&speed_last_permille, 0u, __ATOMIC_RELEASE);" in hfi

    gmem = GPU_MEM.read_text(encoding="utf-8")
    assert "const uint64_t expire_before = began > old ? began - old : 0;" in gmem
    assert "k->since < expire_before" in gmem

    adsp = ADSP_C.read_text(encoding="utf-8")
    assert "for (unsigned i = 0; i < 10; i++) {\n\t\tsleep_us(200);" not in adsp
    assert "if (!ipcrtr_attach && ipcrtr_pkt == NULL) break;" in adsp

    stats = SURF_STATS.read_text(encoding="utf-8")
    assert "__atomic_exchange_n(&gSurfaceMaking, 0, __ATOMIC_RELAXED)" in stats
    assert "__atomic_exchange_n(&gSurfaceFreeing, 0, __ATOMIC_RELAXED)" in stats


def run_epss_adaptive_sim() -> None:
    source = EPSS_C.read_text(encoding="utf-8")
    constants = "\n".join(re.findall(
        r"^#define (?:TICK_MS|DARK_TICK_MS|DAILY_[A-Z_]+|GAMING_[A-Z_]+|BOOST_[A-Z_]+|WI_HINT_[A-Z_]+|"
        r"BATT_[A-Z_]+|PRIME_[A-Z_]+|HOT_TENTHS|RELEASE_TENTHS|CUT_TENTHS|RISE_TICKS|REPORT_MS|TSENS_STALE_MS|EPSS_DOM_[A-Z_]+)\s+.*$",
        source, re.M))
    domains = re.search(r"static struct \{\n\tvm_offset_t base;.*?\n\} dom\[EPSS_DOMAINS\];", source, re.S).group()

    harness = r"""
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "annibale_epss_proto.h"

typedef uintptr_t vm_offset_t;
typedef int wait_result_t;
typedef void *event_t, *thread_t;
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL NULL
#define NSEC_PER_MSEC 1000000ULL
#define NS(ms) ((uint64_t)(ms) * NSEC_PER_MSEC)
""" + constants + "\n" + domains + r"""
static uint32_t mode, profile_override;
static bool gaming_mode, epss_governing, epss_events_enabled;
static uint32_t epss_touch_event;
static struct epss_hint_state epss_hints;
static uint64_t epss_hint_gap_abs, epss_hint_age_abs, epss_hint_hold_abs, epss_hint_run_gap_abs;
static uint64_t epss_early_wakes, epss_early_lifts, epss_hint_thermal_skips;

typedef struct { unsigned num_cpus; struct { uint64_t phys_id; } cpus[8]; } ml_topology_info_t;
static const ml_topology_info_t topology = { .num_cpus = 2, .cpus = { { .phys_id = 0 }, { .phys_id = 7 << 8 } } };
static jmp_buf stop_loop;
static uint64_t now_ns, wait_until, stop_at, touched_at, last_tick_gap;
static uint64_t idle_accum[2];
static uint32_t fake_busy_permille;
static bool fake_gpu_gaming, dark;
static uint32_t tick_count, max_wait_ms;

static uint64_t mach_absolute_time(void) { return now_ns; }
static bool annibale_platform_is_waffle(void) { return true; }
static bool annibale_display_is_off(void) { return dark; }
static void nanoseconds_to_absolutetime(uint64_t n, uint64_t *a) { *a = n; }
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) { *n = a; }
static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }
static bool ml_cpu_idle_time(int cpu, uint64_t *idle) { *idle = idle_accum[cpu]; return true; }
static int32_t annibale_battery_temperature(void) { return 32; }
static bool hottest(int32_t *t, bool *af) { *t = 480; if (af) *af = true; return true; }
static bool adreno8_gpu_gaming_hint(void) { return fake_gpu_gaming; }
static uint64_t annibale_cpufreq_touched(void) { return touched_at; }
static void AnnibaleGPUIdleSpeed(void) { tick_count++; }
static void report(int32_t t, bool v) { (void)t; (void)v; }
static thread_t current_thread(void) { return NULL; }
static void clear_wait(thread_t t, int w) { (void)t; (void)w; }
static void go(uint32_t d, uint32_t n) { dom[d].now = n; }

static void assert_wait_deadline(event_t e, int w, uint64_t deadline) {
    (void)e; (void)w;
    wait_until = deadline;
    if (deadline > now_ns) {
        uint64_t gap_ms = (deadline - now_ns) / NSEC_PER_MSEC;
        last_tick_gap = gap_ms;
        if (gap_ms > max_wait_ms) max_wait_ms = (uint32_t)gap_ms;
    }
}
static void assert_wait_timeout(event_t e, int w, uint32_t period, uint64_t scale) {
    assert_wait_deadline(e, w, now_ns + period * scale);
}
static void thread_block(void *c) {
    (void)c;
    if (wait_until >= stop_at) longjmp(stop_loop, 1);
    uint64_t dt = wait_until - now_ns;
    now_ns = wait_until;
    uint64_t idle_dt = dt * (1000u - fake_busy_permille) / 1000u;
    idle_accum[0] += idle_dt;
    idle_accum[1] += idle_dt;
}
""" + extract_fn(source, "batt_temp_valid", "static inline bool") + \
      extract_fn(source, "epss_urgent_allowed", "static bool") + \
      extract_fn(source, "epss_urgent_lift", "static void") + \
      extract_fn(source, "governor_thread", "static void") + r"""

static void init_domains(void) {
    memset(dom, 0, sizeof(dom));
    memset(&epss_hints, 0, sizeof(epss_hints));
    mode = 1; profile_override = 0; gaming_mode = false; epss_governing = false;
    epss_events_enabled = true; dark = false; touched_at = 0; fake_gpu_gaming = false;
    fake_busy_permille = 0; now_ns = NS(100); idle_accum[0] = idle_accum[1] = 0;
    tick_count = 0; max_wait_ms = 0; last_tick_gap = 0;
    for (unsigned d = 0; d < EPSS_DOMAINS; d++) {
        dom[d].usable = dom[d].ours = (d == 0 || d == 2);
        dom[d].count = 6;
        dom[d].limit = dom[d].ceiling = 5;
        dom[d].boost = 4;          /* 2800 MHz gaming boost */
        dom[d].daily_boost = 2;    /* 1689 / 2265 MHz daily perf/W boost */
        dom[d].batt_warm_cap = 3;  /* 2400 MHz eco/warm cap */
        dom[d].gaming_floor = 2;
        for (unsigned i = 0; i < 6; i++) dom[d].level[i].khz = 500000 + i * 500000;
    }
}

int main(void) {
    /* 1. Sustained stillness in Daily coalesces periodic wakes from 15 ms -> 45 ms */
    init_domains();
    stop_at = NS(900);
    if (!setjmp(stop_loop)) governor_thread(NULL, 0);
    assert(!gaming_mode);
    assert(max_wait_ms == DAILY_IDLE_TICK_MS);
    assert(dom[0].now == 0 && dom[2].now == 0);

    /* 2. Daily touch lifts to efficient daily_boost (level 2), NOT wasteful max boost (level 4) */
    init_domains();
    touched_at = NS(100);
    stop_at = NS(140);
    if (!setjmp(stop_loop)) governor_thread(NULL, 0);
    assert(!gaming_mode);
    assert(dom[0].now == 2 && dom[2].now == 2);

    /* 3. Sustained GPU gaming hint enters Gaming in 45 ticks (675 ms) and stays at 15 ms cadence + full boost */
    init_domains();
    fake_gpu_gaming = true;
    touched_at = NS(800);
    stop_at = NS(900);
    if (!setjmp(stop_loop)) governor_thread(NULL, 0);
    assert(gaming_mode);
    assert(max_wait_ms == TICK_MS);
    assert(dom[2].now >= dom[2].boost);

    /* 4. Eco profile (profile_override = 3) prevents Gaming latch and caps clocks at batt_warm_cap */
    init_domains();
    profile_override = 3;
    fake_gpu_gaming = true;
    fake_busy_permille = 950;
    stop_at = NS(900);
    if (!setjmp(stop_loop)) governor_thread(NULL, 0);
    assert(!gaming_mode);
    assert(dom[0].now <= dom[0].batt_warm_cap && dom[2].now <= dom[2].batt_warm_cap);

    /* 5. Daily non-touch saturation burst (>=80% busy from min OPP) jumps straight to daily_boost in 1 tick */
    init_domains();
    fake_busy_permille = 850;
    stop_at = NS(125); /* single 15 ms tick from 100 -> 115 */
    if (!setjmp(stop_loop)) governor_thread(NULL, 0);
    assert(!gaming_mode);
    assert(dom[0].now >= dom[0].daily_boost && dom[2].now >= dom[2].daily_boost);

    /* 6. Verify GPU pool expiry math does not underflow when k->since > began */
    uint64_t old = 5000000000ULL;
    uint64_t began = 10000000000ULL;
    uint64_t expire_before = began > old ? began - old : 0;
    uint64_t newer_since = began + 1000ULL; /* returned by concurrent close after began */
    assert(!(newer_since < expire_before));
    uint64_t stale_since = began - old - 1ULL;
    assert(stale_since < expire_before);

    puts("PASS: Phase 5A adaptive CPU/GPU scheduling, idle coalescing, eco cap, and GPU pool expiry");
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="phase5a-perf-") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(harness, encoding="utf-8")
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(EPSS_DIR), str(src), "-o", str(exe)],
            check=True,
        )
        res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        print(res.stdout.strip())


def main() -> int:
    check_static_contracts()
    run_epss_adaptive_sim()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
