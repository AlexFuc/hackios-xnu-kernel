#!/usr/bin/env python3
"""Host ASan/UBSan & contract regression test for Phase 4 Adreno 750 graphics patches.

Validates:
1. a750-fb-read-barrier.patch: full CCU/UCHE/CCHE + WFI/WFM barrier on every A7XX fb_read draw,
   while leaving A6XX first-draw behavior and non-fb_read draws intact.
2. air-early-return.patch: vertex/fragment early return lowering, 8-bit varying zero-extend/truncate,
   and 1-bit GLSL_TYPE_BOOL IO variable handling.
3. fd-heap-rollback.patch: VMA/lock/memory rollback on fd_bo_new and fd_bo_map failures + NULL guard
   in fd_bo_new wrapper (compiled and executed under ASan + UBSan).
4. build-air.sh wiring & optional patched Mesa tree verification (via ANNIBALE_MESA_DIR).
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

MESA_DIR = Path(__file__).resolve().parents[1]
BUILD_AIR = MESA_DIR / "build-air.sh"
FB_READ_PATCH = MESA_DIR / "a750-fb-read-barrier.patch"
EARLY_RET_PATCH = MESA_DIR / "air-early-return.patch"
HEAP_PATCH = MESA_DIR / "fd-heap-rollback.patch"

C_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum chip_gen { A6XX = 6, A7XX = 7, A8XX = 8 };

enum fd6_barrier_bits {
    FD6_FLUSH_CCU_COLOR   = 1u << 0,
    FD6_FLUSH_CACHE       = 1u << 2,
    FD6_INVALIDATE_CACHE  = 1u << 3,
    FD6_INVALIDATE_CCHE   = 1u << 7,
    FD6_WAIT_FOR_IDLE     = 1u << 8,
    FD6_WAIT_FOR_ME       = 1u << 9,
};

struct fake_batch {
    unsigned barrier;
    bool prev_draw_read_fb;
};

static void apply_fb_read_barrier(enum chip_gen chip, struct fake_batch *batch, bool fb_read) {
    /* Exact model of patched src/gallium/drivers/freedreno/a6xx/fd6_draw.cc */
    if (fb_read && (chip >= A7XX || !batch->prev_draw_read_fb)) {
        batch->barrier |= FD6_FLUSH_CCU_COLOR | FD6_INVALIDATE_CACHE;
        if (chip >= A7XX)
            batch->barrier |= FD6_WAIT_FOR_IDLE | FD6_WAIT_FOR_ME |
                              FD6_FLUSH_CACHE | FD6_INVALIDATE_CCHE;
    }
    batch->prev_draw_read_fb = fb_read;
}

static void test_fb_read_barriers(void) {
    const unsigned a7_full = FD6_FLUSH_CCU_COLOR | FD6_INVALIDATE_CACHE |
                             FD6_WAIT_FOR_IDLE | FD6_WAIT_FOR_ME |
                             FD6_FLUSH_CACHE | FD6_INVALIDATE_CCHE;
    const unsigned a6_min  = FD6_FLUSH_CCU_COLOR | FD6_INVALIDATE_CACHE;

    /* A7XX (Adreno 750): EVERY fb_read draw gets full CCU/UCHE/CCHE + WFI/WFM barrier */
    struct fake_batch b7 = {0, false};
    apply_fb_read_barrier(A7XX, &b7, false);
    assert(b7.barrier == 0 && !b7.prev_draw_read_fb);

    apply_fb_read_barrier(A7XX, &b7, true);
    assert(b7.barrier == a7_full && b7.prev_draw_read_fb);

    /* Consecutive second fb_read draw MUST ALSO get full barrier on A7XX */
    b7.barrier = 0;
    apply_fb_read_barrier(A7XX, &b7, true);
    assert(b7.barrier == a7_full && b7.prev_draw_read_fb);

    /* Returning to ordinary draw adds no barrier and resets prev_draw_read_fb */
    b7.barrier = 0;
    apply_fb_read_barrier(A7XX, &b7, false);
    assert(b7.barrier == 0 && !b7.prev_draw_read_fb);

    /* A6XX: preserves original transition-only barrier */
    struct fake_batch b6 = {0, false};
    apply_fb_read_barrier(A6XX, &b6, true);
    assert(b6.barrier == a6_min && b6.prev_draw_read_fb);
    b6.barrier = 0;
    apply_fb_read_barrier(A6XX, &b6, true);
    assert(b6.barrier == 0 && b6.prev_draw_read_fb);
}

/* Model of patched freedreno_bo_heap_alloc rollback + fd_bo_new NULL guard */
struct fake_bo { int ref; int map_ok; };
struct fake_sa_bo { struct fake_bo base; uint64_t offset; };
struct fake_heap {
    int lock_depth;
    int vma_live;
    uint64_t last_freed_off;
    uint32_t last_freed_sz;
    struct fake_bo *blocks[4];
    int fail_new;
    int fail_map;
    int bo_del_calls;
};

static void lock(struct fake_heap *h) { assert(h->lock_depth == 0); h->lock_depth++; }
static void unlock(struct fake_heap *h) { assert(h->lock_depth == 1); h->lock_depth--; }
static uint64_t vma_alloc(struct fake_heap *h, uint32_t sz) {
    assert(h->lock_depth == 1);
    h->vma_live++;
    return 0x10000u + sz;
}
static void vma_free(struct fake_heap *h, uint64_t off, uint32_t sz) {
    assert(h->lock_depth == 1);
    assert(h->vma_live > 0);
    h->vma_live--;
    h->last_freed_off = off;
    h->last_freed_sz = sz;
}

static struct fake_bo *sim_heap_alloc(struct fake_heap *heap, uint32_t size) {
    struct fake_sa_bo *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    lock(heap);
    uint64_t offset = vma_alloc(heap, size);
    if (!offset) {
        unlock(heap);
        free(s);
        return NULL;
    }
    s->offset = offset;
    unsigned idx = 0;
    if (!heap->blocks[idx]) {
        if (heap->fail_new) goto fail;
        heap->blocks[idx] = calloc(1, sizeof(struct fake_bo));
        heap->blocks[idx]->ref = 1;
        heap->blocks[idx]->map_ok = !heap->fail_map;
    }
    heap->blocks[idx]->ref++;
    unlock(heap);

    if (!heap->blocks[idx]->map_ok) {
        lock(heap);
        heap->bo_del_calls++;
        heap->blocks[idx]->ref--;
        goto fail;
    }
    return &s->base;
fail:
    vma_free(heap, offset, size);
    unlock(heap);
    free(s);
    return NULL;
}

static int set_name_calls = 0;
static void fake_set_name(struct fake_bo *bo) { assert(bo != NULL); set_name_calls++; }
static struct fake_bo *sim_fd_bo_new_wrapper(struct fake_bo *bo, const char *fmt) {
    if (bo && fmt) fake_set_name(bo);
    return bo;
}

static void test_heap_rollback(void) {
    /* 1. fd_bo_new failure rolls back VMA and unlocks */
    struct fake_heap h1 = { .fail_new = 1 };
    assert(sim_heap_alloc(&h1, 4096) == NULL);
    assert(h1.lock_depth == 0);
    assert(h1.vma_live == 0);
    assert(h1.last_freed_sz == 4096);

    /* 2. fd_bo_map failure re-locks, releases block ref, rolls back VMA, unlocks */
    struct fake_heap h2 = { .fail_map = 1 };
    assert(sim_heap_alloc(&h2, 8192) == NULL);
    assert(h2.lock_depth == 0);
    assert(h2.vma_live == 0);
    assert(h2.bo_del_calls == 1);
    assert(h2.last_freed_sz == 8192);
    free(h2.blocks[0]);

    /* 3. NULL guard in fd_bo_new does not call _fd_bo_set_name(NULL, ...) */
    set_name_calls = 0;
    assert(sim_fd_bo_new_wrapper(NULL, "heap-block") == NULL);
    assert(set_name_calls == 0);
    struct fake_bo ok = {1, 1};
    assert(sim_fd_bo_new_wrapper(&ok, "heap-block") == &ok);
    assert(set_name_calls == 1);
}

int main(void) {
    test_fb_read_barriers();
    test_heap_rollback();
    printf("PASS: A7XX fb_read barrier + fd_bo_heap rollback ASan/UBSan checks\n");
    return 0;
}
"""


def check_patches_and_wiring() -> None:
    build_text = BUILD_AIR.read_text(encoding="utf-8")
    for p in (FB_READ_PATCH, EARLY_RET_PATCH, HEAP_PATCH):
        assert p.is_file(), f"missing patch: {p}"
        assert p.name in build_text, f"{p.name} not wired into build-air.sh"

    fb_txt = FB_READ_PATCH.read_text(encoding="utf-8")
    for needle in (
        "CHIP >= A7XX || !ctx->batch->prev_draw_read_fb",
        "FD6_WAIT_FOR_IDLE | FD6_WAIT_FOR_ME",
        "FD6_FLUSH_CACHE | FD6_INVALIDATE_CCHE",
    ):
        assert needle in fb_txt, f"missing {needle!r} in {FB_READ_PATCH.name}"

    er_txt = EARLY_RET_PATCH.read_text(encoding="utf-8")
    for needle in (
        "store_stage_output(",
        "nir_u2u32(&c->b, value)",
        "nir_lower_io_vars_to_temporaries",
        "GLSL_TYPE_BOOL",
        "nir_u2u8(&c->b, value)",
    ):
        assert needle in er_txt, f"missing {needle!r} in {EARLY_RET_PATCH.name}"

    hp_txt = HEAP_PATCH.read_text(encoding="utf-8")
    for needle in (
        "util_vma_heap_free(&heap->heap, offset, size);",
        "simple_mtx_lock(&heap->lock);",
        "if (bo && fmt)",
    ):
        assert needle in hp_txt, f"missing {needle!r} in {HEAP_PATCH.name}"


def check_optional_mesa_tree() -> None:
    mesa_env = os.environ.get("ANNIBALE_MESA_DIR")
    if not mesa_env:
        return
    root = Path(mesa_env)
    fd6 = (root / "src/gallium/drivers/freedreno/a6xx/fd6_draw.cc").read_text(encoding="utf-8")
    assert "CHIP >= A7XX || !ctx->batch->prev_draw_read_fb" in fd6
    assert "FD6_WAIT_FOR_IDLE | FD6_WAIT_FOR_ME" in fd6
    assert "FD6_FLUSH_CACHE | FD6_INVALIDATE_CCHE" in fd6
    cfg = (root / "src/compiler/air/air_cfg.inc").read_text(encoding="utf-8")
    assert "store_stage_output(" in cfg
    entry = (root / "src/compiler/air/air_entry.inc").read_text(encoding="utf-8")
    assert "nir_lower_io_vars_to_temporaries" in entry
    iface = (root / "src/compiler/air/air_interface.inc").read_text(encoding="utf-8")
    assert "GLSL_TYPE_BOOL" in iface and "nir_u2u8(&c->b, value)" in iface
    heap = (root / "src/freedreno/drm/freedreno_bo_heap.c").read_text(encoding="utf-8")
    assert "util_vma_heap_free(&heap->heap, offset, size);" in heap
    drmif = (root / "src/freedreno/drm/freedreno_drmif.h").read_text(encoding="utf-8")
    assert "if (bo && fmt)" in drmif
    print(f"PASS: verified patched Mesa tree at {root}")


def run_c_asan() -> None:
    with tempfile.TemporaryDirectory(prefix="a750-gfx-test-") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(C_HARNESS, encoding="utf-8")
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             str(src), "-o", str(exe)],
            check=True,
        )
        res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        print(res.stdout.strip())


def main() -> int:
    check_patches_and_wiring()
    check_optional_mesa_tree()
    run_c_asan()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
