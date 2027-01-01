#!/usr/bin/env python3
"""Host ASan/UBSan test of UFS solid-state storage and VFS I/O limit ioctls."""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
UFS_RW = ROOT / "xnu/files/bsd/dev/annibale/annibale_ufs_rw.inc"
UFSHC_H = ROOT / "xnu/files/bsd/dev/annibale/annibale_ufshc.h"
UFSHC_C = ROOT / "xnu/files/bsd/dev/annibale/annibale_ufshc.c"


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth, i = 1, brace + 1
    while depth:
        depth += (source[i] == "{") - (source[i] == "}")
        i += 1
    return source[start:i]


def main() -> int:
    rw_src = UFS_RW.read_text(encoding="utf-8")
    h_src = UFSHC_H.read_text(encoding="utf-8")
    c_src = UFSHC_C.read_text(encoding="utf-8")
    assert "UFSHC_PRD_MAX" in h_src and "UFSHC_PRDT_ENTRIES" in h_src
    assert "ufshc_queue_depth(void)" in h_src and "ufshc_queue_depth(void)" in c_src

    ioctl_fn = extract_function(rw_src, "static int\nufs_ioctl(")
    harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t dev_t;
typedef unsigned long u_long;
typedef char *caddr_t;
typedef void *proc_t;
typedef uint64_t user_addr_t;
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define minor(d) ((d) & 0xffu)
#define UFSHC_PRD_MAX      (256u << 10)
#define UFSHC_PRDT_ENTRIES 64u
#define DK_LOCATION_INTERNAL 1ULL
#define DK_FEATURE_FORCE_UNIT_ACCESS (1u << 0)
#define DK_FEATURE_UNMAP             (1u << 1)
#define DK_FEATURE_BARRIER           (1u << 2)

enum {
    DKIOCISSOLIDSTATE = 1,
    DKIOCGETTHROTTLEMASK,
    DKIOCISVIRTUAL,
    DKIOCGETLOCATION,
    DKIOCGETBLOCKSIZE,
    DKIOCSETBLOCKSIZE,
    DKIOCGETPHYSICALBLOCKSIZE,
    DKIOCGETBLOCKCOUNT,
    DKIOCISWRITABLE,
    DKIOCGETMAXBLOCKCOUNTREAD,
    DKIOCGETMAXBLOCKCOUNTWRITE,
    DKIOCGETMAXBYTECOUNTREAD,
    DKIOCGETMAXBYTECOUNTWRITE,
    DKIOCGETMAXSEGMENTCOUNTREAD,
    DKIOCGETMAXSEGMENTCOUNTWRITE,
    DKIOCGETMAXSEGMENTBYTECOUNTREAD,
    DKIOCGETMAXSEGMENTBYTECOUNTWRITE,
    DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT,
    DKIOCGETCOMMANDPOOLSIZE,
    DKIOCSYNCHRONIZECACHE,
    DKIOCUNMAP,
    DKIOCGETFEATURES,
};

typedef struct { uint64_t offset, length; } dk_extent_t;
typedef struct { void *extents; uint32_t extentsCount; } dk_unmap_t;
struct ufs_part_info { uint32_t block_size; };
struct ufs_page_t { struct ufs_part_info part[4]; };
static struct ufs_page_t page_data = { .part = { {4096}, {4096}, {4096}, {4096} } };
static struct ufs_page_t *ufs_page = &page_data;
static bool ufs_ready = true, ufs_native_on = true;
static uint32_t ufs_parts = 4, ufs_bsize[4] = {4096, 4096, 4096, 4096};
static uint8_t ufs_lun[4] = {0, 0, 0xff, 0};
static uint64_t ufs_lun_offset[4] = {0, 0, 0, 0};
static int ufs_darwin_var_part = 1;
static uint64_t ufs_buffer_size = 1024 * 1024;
static uint32_t fake_qdepth = 30;
static uint64_t ufs_part_bytes(uint32_t p) { (void)p; return 64ULL << 20; }
static uint32_t ufshc_queue_depth(void) { return fake_qdepth; }
static int ufshc_sync_cache(uint8_t lun) { (void)lun; return 0; }
static int ufshc_unmap(uint8_t lun, uint64_t lba, uint32_t blks) { (void)lun; (void)lba; (void)blks; return 0; }
static int copyin(user_addr_t src, void *dst, size_t n) { (void)src; memset(dst, 0, n); return 0; }
""" + ioctl_fn + r"""
int main(void) {
    uint32_t u32 = 0;
    uint64_t u64 = 0;

    assert(ufs_ioctl(0, DKIOCISSOLIDSTATE, (caddr_t)&u32, 0, NULL) == 0 && u32 == 1);
    assert(ufs_ioctl(1, DKIOCGETTHROTTLEMASK, (caddr_t)&u64, 0, NULL) == 0 && u64 == 1ULL);
    assert(ufs_ioctl(0, DKIOCISVIRTUAL, (caddr_t)&u32, 0, NULL) == 0 && u32 == 0);
    assert(ufs_ioctl(0, DKIOCGETLOCATION, (caddr_t)&u64, 0, NULL) == 0 && u64 == DK_LOCATION_INTERNAL);

    assert(ufs_ioctl(1, DKIOCGETMAXBLOCKCOUNTREAD, (caddr_t)&u64, 0, NULL) == 0 && u64 == 256);
    assert(ufs_ioctl(1, DKIOCGETMAXBLOCKCOUNTWRITE, (caddr_t)&u64, 0, NULL) == 0 && u64 == 256);
    assert(ufs_ioctl(1, DKIOCGETMAXBYTECOUNTREAD, (caddr_t)&u64, 0, NULL) == 0 && u64 == 1024 * 1024);
    assert(ufs_ioctl(1, DKIOCGETMAXBYTECOUNTWRITE, (caddr_t)&u64, 0, NULL) == 0 && u64 == 1024 * 1024);
    assert(ufs_ioctl(1, DKIOCGETMAXSEGMENTCOUNTREAD, (caddr_t)&u64, 0, NULL) == 0 && u64 == 64);
    assert(ufs_ioctl(1, DKIOCGETMAXSEGMENTCOUNTWRITE, (caddr_t)&u64, 0, NULL) == 0 && u64 == 64);
    assert(ufs_ioctl(1, DKIOCGETMAXSEGMENTBYTECOUNTREAD, (caddr_t)&u64, 0, NULL) == 0 && u64 == 256 * 1024);
    assert(ufs_ioctl(1, DKIOCGETMAXSEGMENTBYTECOUNTWRITE, (caddr_t)&u64, 0, NULL) == 0 && u64 == 256 * 1024);
    assert(ufs_ioctl(1, DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT, (caddr_t)&u64, 0, NULL) == 0 && u64 == 4);

    /* Native LUN partition exposes full UFSHC slot depth; unmapped/mailbox partition reports 1. */
    assert(ufs_ioctl(1, DKIOCGETCOMMANDPOOLSIZE, (caddr_t)&u32, 0, NULL) == 0 && u32 == 30);
    assert(ufs_ioctl(2, DKIOCGETCOMMANDPOOLSIZE, (caddr_t)&u32, 0, NULL) == 0 && u32 == 1);
    ufs_native_on = false;
    assert(ufs_ioctl(1, DKIOCGETCOMMANDPOOLSIZE, (caddr_t)&u32, 0, NULL) == 0 && u32 == 1);
    ufs_native_on = true;

    /* Read-only policy preserved: only darwin_var (part 1) is writable. */
    assert(ufs_ioctl(0, DKIOCISWRITABLE, (caddr_t)&u32, 0, NULL) == 0 && u32 == 0);
    assert(ufs_ioctl(1, DKIOCISWRITABLE, (caddr_t)&u32, 0, NULL) == 0 && u32 == 1);
    assert(ufs_ioctl(0, DKIOCSYNCHRONIZECACHE, (caddr_t)&u32, 0, NULL) == EROFS);

    puts("PASS: UFS solid-state storage, throttle mask, PRDT limits, and queue depth ioctls");
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="ufs-io-attr-") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(harness, encoding="utf-8")
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             str(src), "-o", str(exe)],
            check=True,
        )
        res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        print(res.stdout.strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
