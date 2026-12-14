#!/usr/bin/env python3
"""Exercise path mounts against a counted block device, including a shared container."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "xnu/files/bsd/miscfs/apfs/apfs_vfsops_mount.inc"

FIXTURE = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int io, users, opens; } *vnode_t;
typedef void *vfs_context_t;
#define user_addr_t const char *
struct apfs_mount {
    vnode_t am_devvp;
    bool am_owns_devvp, am_shares_devvp;
    int am_open_mode;
    void *am_w;
    struct apfs_mount *am_next;
    char f_mntfromname[64];
};
typedef struct apfs_mount *mount_t;
static struct apfs_mount *apfs_mounts, *apfs_the_mount;
static vnode_t device;
static int ref_error, mount_error, open_error;

#define NULLVP NULL
#undef USER_ADDR_NULL
#define USER_ADDR_NULL NULL
#define FREAD 1
#define FWRITE 2
#define MAXPATHLEN 256
#define CAST_DOWN(type, x) ((type)(x))
#define APFS_MP(mp) (mp)
#define vfs_statfs(mp) (mp)
#define vfs_isupdate(mp) false
#define vfs_iswriteupgrade(mp) false
#define vfs_iskernelmount(mp) true
#define vfs_isrdonly(mp) true
#define kalloc_data(n, flags) malloc(n)
#define kfree_data(p, n) free(p)
#define copyinstr(src, dst, n, len) ((void)(len), EINVAL)
#undef strlcpy
#define strlcpy(dst, src, n) ((size_t)snprintf(dst, n, "%s", src))
#define apfs_parse_spec(p, c, v) 0
#define apfs_device_held(dev) (apfs_mounts != NULL)
#define vnode_isblk(vp) true
#define lck_mtx_lock(lock) ((void)0)
#define lck_mtx_unlock(lock) ((void)0)
#define apfs_free_mount(am) ((void)0)
#define vnode_lookup(path, flags, result, ctx) (*(result) = device, device->io++, 0)
#define VNOP_OPEN(vp, mode, ctx) (open_error ? open_error : ((vp)->opens++, 0))
#define VNOP_CLOSE(vp, mode, ctx) close_device(vp)

int vnode_ref(vnode_t vp) {
    assert(vp->io > 0);
    if (ref_error) return ref_error;
    vp->users++;
    return 0;
}
void vnode_rele(vnode_t vp) { assert(vp->io && vp->users > 0); vp->users--; }
static void vnode_put(vnode_t vp) { assert(vp->io > 0); vp->io--; }
void vnode_getalways(vnode_t vp) { assert(vp->users > 0); vp->io++; }
static int close_device(vnode_t vp) {
    assert(vp->io > 0 && vp->opens > 0 && vp->users == 0);
    vp->opens--;
    return 0;
}
static int attach(mount_t mp, vnode_t vp) {
    assert(vp->io > 0);
    if (mount_error) return mount_error;
    mp->am_devvp = vp;
    mp->am_next = apfs_mounts;
    apfs_mounts = mp;
    return 0;
}
#define apfs_mountroot(mp, vp, ctx) attach(mp, vp)
#define apfs_mount_common(mp, vp, ctx, c, v) attach(mp, vp)
"""

CASES = r"""
int main(void) {
    struct apfs_mount system = {0}, other = {0}, root = {0};
    device = calloc(1, sizeof(*device));
    assert(!apfs_mount(&system, NULL, "/dev/test", NULL));
    assert(!device->io && device->users == 1 && device->opens == 1);
    open_error = EBUSY;
    mount_error = EIO;
    assert(apfs_mount(&other, NULL, "/dev/test", NULL) == EIO);
    assert(!device->io && device->users == 1 && device->opens == 1);
    mount_error = 0;
    assert(!apfs_mount(&other, NULL, "/dev/test", NULL));
    assert(!device->io && device->users == 2 && device->opens == 1);
    apfs_volume_close(&other, NULL);
    /* devfs is flushed here, before shutdown reaches the system mount. */
    assert(!device->io && device->users == 1 && device->opens == 1);
    apfs_volume_close(&system, NULL);
    assert(!device->io && !device->users && !device->opens);

    assert(apfs_mount(&system, NULL, "/dev/test", NULL) == EBUSY);
    open_error = 0;
    ref_error = ENOENT;
    assert(apfs_mount(&system, NULL, "/dev/test", NULL) == ENOENT);
    ref_error = 0;
    mount_error = EIO;
    assert(apfs_mount(&system, NULL, "/dev/test", NULL) == EIO);
    assert(!device->io && !device->users && !device->opens);
    mount_error = 0;
    device->io = 1;
    assert(!apfs_mount(&root, device, NULL, NULL));
    apfs_volume_close(&root, NULL);
    assert(device->io == 1 && !device->users && !device->opens);
    free(device);
    puts("APFS device references: lookup, shared mount, rollback and borrowed root passed");
}
"""

source = SOURCE.read_text()
body = source[source.index("static int\napfs_open_device("):source.index("static int\napfs_unmount(")]
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "mount"
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Werror",
                    "-x", "c", "-", "-o", binary], input=FIXTURE + body + CASES,
                   text=True, check=True)
    subprocess.run([binary], check=True)
