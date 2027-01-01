#!/usr/bin/env python3
"""Host ASan/UBSan regression test for waffle_perf_bench.inc statistics and wiring."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INC = ROOT / "tools" / "waffle" / "userland" / "src" / "waffle_perf_bench.inc"
PROBE = ROOT / "tools" / "waffle" / "userland" / "src" / "waffle_probe.m"


def extract_stats_block(text: str) -> str:
    start = text.index("/* PERF_BENCH_STATS_BEGIN */")
    end = text.index("/* PERF_BENCH_STATS_END */")
    return text[start:end]


def main() -> int:
    inc_text = INC.read_text(encoding="utf-8")
    probe_text = PROBE.read_text(encoding="utf-8")

    # Verify wiring & DKIOC constants against XNU 12377.121.6 bsd/sys/disk.h
    for needle in (
        '#include "waffle_perf_bench.inc"',
        'strcmp(argv[1], "perf-storage")',
        'strcmp(argv[1], "perf-cpu")',
        'strcmp(argv[1], "perf-gpu")',
        'strcmp(argv[1], "perf-wireless")',
    ):
        assert needle in probe_text, f"missing in waffle_probe.m: {needle}"

    for needle in (
        "_IOR('d', 79, uint32_t)",  # DKIOCISSOLIDSTATE
        "_IOR('d', 80, uint64_t)",  # DKIOCGETTHROTTLEMASK
        "_IOR('d', 78, uint32_t)",  # DKIOCGETCOMMANDPOOLSIZE
        "kern.annibale.perf_profile",
        "kern.annibale.perf_gaming",
        "kern.annibale.gpu_fault",
        "kern.annibale.gpu_rests",
        "kern.annibale.wifi_card",
        "kern.annibale.wifi_rings",
        "kern.annibale.btstat",
        "WAFFLE_SIOCGA80211",
        "cmd_perf_wireless",
    ):
        assert needle in inc_text, f"missing in waffle_perf_bench.inc: {needle}"

    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    assert cc, "host C compiler not found"
    block = extract_stats_block(inc_text)

    harness = r"""
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
""" + block + r"""
static bool approx(double a, double b, double eps) {
    return fabs(a - b) <= eps;
}

int main(void) {
    /* 1. Empty and NULL input safety */
    struct perf_bench_stats st;
    perf_compute_stats(NULL, 0, &st);
    assert(st.count == 0 && st.avg_ms == 0.0 && st.low1_fps == 0.0);

    /* 2. 100-frame gaming series: 98 frames at 8.0ms (125fps), 1 at 16.0ms, 1 spike at 20.0ms */
    double frames[100];
    for (int i = 0; i < 98; i++) frames[i] = 8.0;
    frames[98] = 16.0;
    frames[99] = 20.0;
    perf_compute_stats(frames, 100, &st);
    assert(st.count == 100);
    assert(approx(st.p50_ms, 8.0, 1e-6));
    assert(approx(st.p95_ms, 8.0, 1e-6));
    assert(approx(st.p99_ms, 16.0, 1e-6));
    assert(approx(st.max_ms, 20.0, 1e-6));
    /* Slowest ceil(1% of 100) = 1 frame -> 20.0ms -> 50.0 fps */
    assert(approx(st.low1_fps, 50.0, 1e-3));
    assert(st.over_8p3ms == 2);
    assert(st.over_16p7ms == 1);

    /* 3. Negative sample clamping & single-element safety */
    double neg[2] = { -5.0, 10.0 };
    perf_compute_stats(neg, 2, &st);
    assert(st.count == 2 && approx(st.avg_ms, 5.0, 1e-6) && approx(st.max_ms, 10.0, 1e-6));
    assert(approx(st.low1_fps, 100.0, 1e-3));

    /* 4. FNV-1a determinism and sensitivity */
    const uint8_t a[4] = { 1, 2, 3, 4 };
    const uint8_t b[4] = { 1, 2, 3, 5 };
    assert(perf_fnv1a32(a, 4) == perf_fnv1a32(a, 4));
    assert(perf_fnv1a32(a, 4) != perf_fnv1a32(b, 4));

    printf("waffle_perf_bench host tests PASS\n");
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="test-waffle-perf-bench-") as d:
        src = Path(d) / "t.c"
        exe = Path(d) / ("t.exe" if os.name == "nt" else "t")
        src.write_text(harness, encoding="utf-8")
        cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-fsanitize=address,undefined", str(src), "-o", str(exe)]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
