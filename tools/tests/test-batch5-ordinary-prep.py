#!/usr/bin/env python3
"""Host regression tests for Batch 5 ordinary fixes (MiniIOSurfaceStats & SSC prox_edges reset)."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def test_surface_stats(root: Path):
    stats = (root / "xnu/files/iokit/Kernel/MiniIOSurfaceStats.inc").read_text(encoding="utf-8")
    m = re.search(r"void\s+MiniIOSurfaceCost\(.*?\n\}", stats, re.S)
    assert m, "MiniIOSurfaceCost not found"
    fn = m.group(0)
    code = r'''
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
#define NSEC_PER_USEC 1000ULL
static uint32_t gSurfacesGivenAgain, gSurfacesMade, gSurfacesFreed;
static uint64_t gSurfaceMaking, gSurfaceFreeing;
static int inject_concurrent_add;
static uint32_t OSBitAndAtomic(uint32_t mask, uint32_t *addr) {
    return __atomic_fetch_and(addr, mask, __ATOMIC_RELAXED);
}
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *nanos) {
    if (inject_concurrent_add) {
        /* Simulate a concurrent surface creation completing between read and non-atomic zero. */
        __atomic_fetch_add(&gSurfaceMaking, 500000ULL, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gSurfacesMade, 1u, __ATOMIC_RELAXED);
        inject_concurrent_add = 0;
    }
    *nanos = ticks;
}
''' + fn + r'''
int main(void) {
    gSurfacesMade = 2;
    gSurfaceMaking = 200000ULL;
    gSurfacesFreed = 1;
    gSurfaceFreeing = 50000ULL;
    inject_concurrent_add = 1;
    uint32_t made = 0, freed = 0, again = 0;
    uint64_t making = 0, freeing = 0;
    MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
    assert(made == 2 && making == 100 && freed == 1 && freeing == 50);
    /* Concurrent add during absolutetime_to_nanoseconds must NOT be wiped by a trailing non-atomic = 0. */
    assert(gSurfacesMade == 1);
    assert(gSurfaceMaking == 500000ULL);
    MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
    assert(made == 1 && making == 500);
    puts("PASS: MiniIOSurfaceCost preserves concurrent 64-bit ticks via atomic exchange");
    return 0;
}
'''
    cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
    with tempfile.TemporaryDirectory(prefix="test-surface-stats-") as td:
        p = Path(td)
        c = p / "t.c"
        exe = p / ("t.exe" if os.name == "nt" else "t")
        c.write_text(code, encoding="utf-8")
        subprocess.run([cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)], check=True)
        r = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
        print(r.stdout.strip())


def test_ssc_prox_reset(root: Path):
    ssc = (root / "xnu/files/bsd/dev/annibale/annibale_sensors_ssc.inc").read_text(encoding="utf-8")
    idx = ssc.index("if (ssc_channels & ENV_ALS)")
    block = ssc[idx:ssc.index("ssc_channels = 0;", idx) + len("ssc_channels = 0;")]
    code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define ENV_ALS 1u
#define ENV_PROX 2u
#define ENV_BACK 4u
#define bzero(p, n) memset((p), 0, (n))
struct edge { uint64_t received_at; uint32_t sequence; uint8_t near; };
static unsigned ssc_channels = ENV_ALS | ENV_PROX | ENV_BACK;
static uint64_t als_received_at = 11, prox_received_at = 22, back_received_at = 33;
static uint32_t prox_edge_head = 2, prox_edge_count = 2, prox_edge_sequence = 7;
static struct edge prox_edges[4] = {{10, 6, 1}, {20, 7, 0}};
static bool front_ir_valid = true;
int main(void) {
''' + block + r'''
    assert(als_received_at == 0 && prox_received_at == 0 && back_received_at == 0);
    assert(prox_edge_count == 0 && prox_edge_head == 0);
    assert(prox_edges[0].received_at == 0 && prox_edges[1].received_at == 0);
    /* Sequence stays monotonic; I2C-owned front_ir_valid is untouched. */
    assert(prox_edge_sequence == 7);
    assert(front_ir_valid == true);
    puts("PASS: SSC disconnect clears stale prox_edges while preserving monotonic sequence and I2C front_ir_valid");
    return 0;
}
'''
    cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
    with tempfile.TemporaryDirectory(prefix="test-ssc-prox-") as td:
        p = Path(td)
        c = p / "t.c"
        exe = p / ("t.exe" if os.name == "nt" else "t")
        c.write_text(code, encoding="utf-8")
        subprocess.run([cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)], check=True)
        r = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
        print(r.stdout.strip())


if __name__ == "__main__":
    target = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT
    test_surface_stats(target)
    test_ssc_prox_reset(target)
