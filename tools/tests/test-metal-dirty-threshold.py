#!/usr/bin/env python3
"""Exercise actual Metal buffer-dirty tracker against the pre-hash Recovery policy.

No Metal, GPU, device or Apple SDK is needed. The test extracts the production
definitions/wrappers, substituting only a sequential lock double and opaque id.
It fails the previous Wave31 enlarged overflow limits at the specific boundary.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

DRIVER=Path(__file__).resolve().parents[1]/"userland-driver"/"annibalemetal_blit.inc"

PREFIX=r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
typedef void *id;
typedef unsigned os_unfair_lock;
#define OS_UNFAIR_LOCK_INIT 0u
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static void os_unfair_lock_lock(os_unfair_lock *l){CHECK(*l==0);*l=1;}
static void os_unfair_lock_unlock(os_unfair_lock *l){CHECK(*l==1);*l=0;}
"""
HARNESS=r"""
/* Reference policy from 1ee4053: exact membership until cap distinct keys;
 * a duplicate does not overflow; the next distinct key makes all queries dirty. */
struct oracle { uintptr_t key[1024]; unsigned count,limit; bool overflow; };
static void reference_insert(struct oracle *r,uintptr_t key) {
    if (r->overflow) return;
    for (unsigned i=0;i<r->count;i++) if(r->key[i]==key)return;
    if(r->count==r->limit)r->overflow=true;
    else r->key[r->count++]=key;
}
static bool reference_contains(const struct oracle *r,uintptr_t key) {
    if(r->overflow)return true;
    for(unsigned i=0;i<r->count;i++)if(r->key[i]==key)return true;
    return false;
}
static void compare_set(unsigned cap,unsigned actual_max,unsigned old_max) {
    uintptr_t *set=calloc(cap,sizeof(*set)); CHECK(set);
    struct oracle r={.limit=old_max};
    unsigned count=0;bool overflow=false;
    uintptr_t key[1025];
    /* Deliberate clustered hash slots and colliding probe chains. */
    uintptr_t candidate=16;
    for(unsigned i=0;i<32;i++,candidate+=16) {
        while(rw_buf_hash_slot(candidate,cap-1u)!=0)candidate+=16;
        key[i]=candidate;
    }
    for(unsigned i=32;i<=old_max;i++)key[i]=(uintptr_t)0x10000000u+(uintptr_t)i*16u;
    const uintptr_t unknown=(uintptr_t)0x7ffffef0u;
    for(unsigned i=0;i<old_max;i++) {
        reference_insert(&r,key[i]);rw_buf_set_insert(set,&count,&overflow,cap,actual_max,key[i]);
        CHECK(count==r.count && overflow==r.overflow);
        CHECK(!overflow);
        for(unsigned j=0;j<=i;j++)
            CHECK(rw_buf_set_contains(set,count,overflow,cap,key[j])==reference_contains(&r,key[j]));
        CHECK(!rw_buf_set_contains(set,count,overflow,cap,unknown));
        /* Repeated keys never increase the count or force synchronization. */
        reference_insert(&r,key[i]);rw_buf_set_insert(set,&count,&overflow,cap,actual_max,key[i]);
        CHECK(count==r.count && overflow==r.overflow);
    }
    CHECK(count==old_max && !overflow);
    reference_insert(&r,key[0]);rw_buf_set_insert(set,&count,&overflow,cap,actual_max,key[0]);
    CHECK(!overflow);
    reference_insert(&r,key[old_max]);
    rw_buf_set_insert(set,&count,&overflow,cap,actual_max,key[old_max]);
    if (overflow!=r.overflow) {
        fprintf(stderr,"Recovery cap %u: expected conservative overflow at distinct %u; got overflow=%u count=%u (actual max %u)\n",
                old_max,old_max+1u,overflow,count,actual_max);
        exit(1);
    }
    CHECK(count==old_max);
    CHECK(rw_buf_set_contains(set,count,overflow,cap,unknown));
    for(unsigned i=0;i<=old_max;i++)
        CHECK(rw_buf_set_contains(set,count,overflow,cap,key[i])==reference_contains(&r,key[i]));
    puts(old_max==256 ? "exec: 256 keys, 257th synchronizes" : "render: 1024 keys, 1025th synchronizes");
    free(set);
}
int main(int argc,char **argv) {
    CHECK(RW_BUF_EXEC_DIRTY_CAP==512u);
    CHECK(RW_BUF_RENDER_DIRTY_CAP==4096u);
    if(argc==2 && strcmp(argv[1],"exec")==0) {
        compare_set(RW_BUF_EXEC_DIRTY_CAP,RW_BUF_EXEC_DIRTY_MAX,256u);return 0;
    }
    if(argc==2 && strcmp(argv[1],"render")==0) {
        compare_set(RW_BUF_RENDER_DIRTY_CAP,RW_BUF_RENDER_DIRTY_MAX,1024u);return 0;
    }
    compare_set(RW_BUF_EXEC_DIRTY_CAP,RW_BUF_EXEC_DIRTY_MAX,256u);
    compare_set(RW_BUF_RENDER_DIRTY_CAP,RW_BUF_RENDER_DIRTY_MAX,1024u);
    CHECK(!rw_buf_is_gpu_dirty((id)0));
    rw_buf_mark_gpu_dirty((id)0);
    rw_buf_mark_render_dirty((id)0);
    CHECK(!rw_buf_exec_dirty_count && !rw_buf_render_dirty_count);
    rw_buf_mark_render_dirty((id)(uintptr_t)0x1000);
    rw_buf_mark_gpu_dirty((id)(uintptr_t)0x2000);
    CHECK(rw_buf_is_gpu_dirty((id)(uintptr_t)0x1000));
    CHECK(rw_buf_is_gpu_dirty((id)(uintptr_t)0x2000));
    CHECK(!rw_buf_is_gpu_dirty((id)(uintptr_t)0x3000));
    for(unsigned i=0;i<256u;i++)
        rw_buf_mark_gpu_dirty((id)(uintptr_t)(0x4000u+i*16u));
    CHECK(rw_buf_exec_dirty_overflow);
    CHECK(rw_buf_is_gpu_dirty((id)(uintptr_t)0x3000));
    rw_buf_gpu_dirty_clear();
    CHECK(!rw_buf_exec_dirty_count && !rw_buf_exec_dirty_overflow);
    CHECK(rw_buf_is_gpu_dirty((id)(uintptr_t)0x1000));
    CHECK(!rw_buf_is_gpu_dirty((id)(uintptr_t)0x2000));
    CHECK(!rw_buf_is_gpu_dirty((id)(uintptr_t)0x3000));
    for(unsigned i=0;i<1024u;i++)
        rw_buf_mark_render_dirty((id)(uintptr_t)(0x9000u+i*16u));
    CHECK(rw_buf_render_dirty_overflow);
    rw_buf_gpu_dirty_clear();
    CHECK(rw_buf_render_dirty_overflow && rw_buf_is_gpu_dirty((id)(uintptr_t)0x3000));
    CHECK(rw_buf_dirty_lock==0);
    puts("PASS: production wrappers, colliding keys, exact Recovery overflow, exec clearing and sticky render");
    return 0;
}
"""

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source",type=Path,default=DRIVER,help="source file; previous larger thresholds must fail")
    p.add_argument("--sanitize",action="store_true")
    p.add_argument("--kind",choices=("all","exec","render"),default="all")
    args=p.parse_args()
    source=args.source.read_text(encoding="utf-8")
    start=source.index("#define RW_BUF_EXEC_DIRTY_CAP")
    end=source.index("/* Blit calls only record work.",start)
    with tempfile.TemporaryDirectory(prefix="metal-dirty-threshold-") as tmp:
        d=Path(tmp)
        fixture=d/"fixture.c"
        fixture.write_text(PREFIX+source[start:end]+HARNESS,encoding="utf-8")
        exe=d/("fixture.exe" if os.name=="nt" else "fixture")
        flags=["-std=c11","-O2","-Wall","-Wextra","-Werror"]
        if args.sanitize:
            flags+=["-fsanitize=address,undefined,bounds","-fno-sanitize-recover=all"]
        subprocess.run(shlex.split(os.environ.get("CC","cc"))+flags+[str(fixture),"-o",str(exe)],check=True)
        subprocess.run([str(exe),args.kind],check=True)
if __name__=="__main__":main()
