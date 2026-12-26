"""Host-only regression of local PCM startup; all hardware calls are stubs.

Extracts just the ordinary allocation/startup tail and PCM ring sink from
production. No kernel, actual threads, audio service, recording or device.
"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import sys

ROOT=Path(__file__).resolve().parents[2]
SOURCE=Path(sys.argv[1]) if len(sys.argv)==2 else ROOT/'xnu/files/bsd/dev/annibale/annibale_audio_reach.c'
text=SOURCE.read_text(encoding="utf-8")

def function(name):
    m=re.search(r'(?:static )?(?:void|uint32_t)\s+'+name+r'\([^;]*?\)\s*\{',text)
    assert m, name
    end, depth=m.end(),1
    while depth:
        depth+=(text[end]=='{')-(text[end]=='}')
        end+=1
    return text[m.start():end]

init=function('annibale_audio_reach_init')
tail=init[init.index('/* 4. Allocate local PCM ring'):]
# The tail's only hardware-related functions are inert counters in the fixture.
# No bootstrap, address mapping or firmware initialization is part of the test.
code=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define Z_WAITOK 0
#define Z_ZERO 0
#define KERN_SUCCESS 0
#define RATE 48000u
#define CHANNELS 2u
#define RESTART_MS 25u
#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_MSEC 1000000ULL
#define RING_FRAMES 32u
#define RING_MASK (RING_FRAMES-1u)
#define __DEVOLATILE(t,v) ((t)(uintptr_t)(v))
typedef int thread_t;
typedef int kern_return_t;
typedef void *event_t;
static int16_t ring[CHANNELS*RING_FRAMES], *ring_storage;
static uint32_t ring_head,ring_tail,in_flight_mask, reach_sync_mode;
static volatile bool reach_write_failed, reach_sound_wake;
static bool allocation_failure,thread_failure,locked,waffle;
static bool complete,thread_started,event_set;
static unsigned allocations,threads,priority_threads,published,named,deallocated,prepared,wakeups;
static uint64_t clock_now=100000;
static void *audio_spin_lock;
static struct { bool joint; uint32_t joint_at, written, last_chunk_frames; uint64_t written_at, last_chunk_at, submission; } stream;
static uint32_t reach_extra_db __attribute__((unused));
static uint32_t (*published_sink)(const int16_t *,uint32_t,uint64_t);
static uint32_t reach_audio_sink(const int16_t *,uint32_t,uint64_t);
static void say(const char *fmt, ...) {
    if (strstr(fmt,"initialization completed") || strstr(fmt,"feeder launched"))
        complete=true;
}
static void *kalloc_data(size_t n,unsigned f) {
    (void)f; assert(n==sizeof(ring)); allocations++;
    return allocation_failure ? NULL : ring;
}
static void annibale_guard_configure(bool h,uint32_t v) {(void)h;(void)v;prepared++;}
static void annibale_guard_attenuation(uint32_t v) {(void)v;prepared++;}
static void configure_i2s_pins(void) {prepared++;}
static bool annibale_audio_amp_probe(void) {prepared++;return true;}
static bool PE_parse_boot_argn(const char *n,void *v,unsigned s) {(void)n;(void)v;(void)s;return false;}
static bool annibale_platform_is_waffle(void) __attribute__((unused));
static bool annibale_platform_is_waffle(void) {return waffle;}
static void reach_gpr_event(void) {}
static void reach_feeder_thread(void) {}
static void annibale_adsp_set_gpr_event(void (*fn)(void)) {assert(fn==reach_gpr_event);event_set=true;}
static void annibale_audio_set_sink(const char *n,uint32_t (*fn)(const int16_t *,uint32_t,uint64_t)) {
    assert(!strcmp(n,"annibale-reach") && fn==reach_audio_sink);
    assert(thread_started && event_set && ring_storage!=NULL);
    published++;published_sink=fn;
}
static int kernel_thread_start(void (*fn)(void),void *arg,thread_t *th) {
    assert(fn==reach_feeder_thread && !arg && event_set);
    threads++;
    if(thread_failure) return 17;
    thread_started=true; *th=5;return KERN_SUCCESS;
}
static int kernel_thread_start_priority(void (*fn)(void),void *arg,int prio,thread_t *th) __attribute__((unused));
static int kernel_thread_start_priority(void (*fn)(void),void *arg,int prio,thread_t *th) {
    assert(prio>0);priority_threads++;return kernel_thread_start(fn,arg,th);
}
static void thread_set_thread_name(thread_t th,const char *name) {assert(th==5 && *name);named++;}
static void thread_deallocate(thread_t th) {assert(th==5);deallocated++;}
static uint64_t mach_absolute_time(void) {return clock_now;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns) {*ns=t;}
static void lck_spin_lock(void *p) {(void)p;assert(!locked);locked=true;}
static void lck_spin_unlock(void *p) {(void)p;assert(locked);locked=false;}
static void thread_wakeup(event_t v) {(void)v;wakeups++;}
SINK
static void init_tail(void) {
INIT_TAIL
int main(int argc,char **argv) {
    assert(argc==2);
    allocation_failure=!strcmp(argv[1],"alloc-fail");
    thread_failure=!strcmp(argv[1],"thread-fail");
    waffle=!strcmp(argv[1],"waffle");
    int16_t data[4]={123,-456,789,-12};
    if (!strcmp(argv[1],"no-ring")) {
        assert(reach_audio_sink(data,2,1)==0);
        assert(!ring_head && !wakeups && !published);
        puts("no ring: no accepted PCM");return 0;
    }
    init_tail();
    assert(allocations==1);
    if (allocation_failure) {
        assert(!ring_storage && !prepared && !threads && !published && !complete);
        assert(reach_write_failed && !event_set);
        assert(reach_audio_sink(data,2,1)==0 && !ring_head);
    } else if(thread_failure) {
        assert(ring_storage && threads==1 && !thread_started && !published);
        assert(reach_write_failed && !named && !deallocated && !complete);
        assert(reach_audio_sink(data,2,1)==0 && !ring_head);
    } else {
        assert(ring_storage && threads==1 && published==1 && complete);
        assert(thread_started && named==1 && deallocated==1 && !reach_write_failed);
        assert(published_sink(data,2,1)==2 && ring_head==2 && wakeups==1);
        assert(ring[0]==123 && ring[1]==-456 && ring[2]==789 && ring[3]==-12);
        ring_head=RING_FRAMES; ring_tail=0;
        assert(published_sink(data,2,1)==0 && ring_head==RING_FRAMES);
        reach_write_failed=true;
        assert(published_sink(data,2,1)==0 && ring_head==RING_FRAMES);
#if defined(KERNEL)
        assert(priority_threads==(unsigned)waffle);
#else
        assert(priority_threads==0);
#endif
    }
    puts("normal PCM lifecycle contract");
    return 0;
}
'''
code=code.replace('SINK',function('reach_audio_sink')).replace('INIT_TAIL',tail)
cc=os.environ.get('CC') or shutil.which('clang') or shutil.which('gcc') or 'cc'
fails=[]
with tempfile.TemporaryDirectory(prefix='audio-startup-host-') as tmp:
    p=Path(tmp); source=p/'fixture.c'; source.write_text(code,encoding='utf-8')
    for kernel in (False,True):
        exe=p/('fixture-kernel.exe' if kernel else 'fixture-host.exe')
        args=[cc,'-std=gnu11','-Wall','-Wextra','-Werror','-O2']
        if kernel: args+=['-DKERNEL']
        subprocess.run(args+[str(source),'-o',str(exe)],check=True)
        for case in ('no-ring','alloc-fail','thread-fail','normal','waffle'):
            result=subprocess.run([str(exe),case],capture_output=True,text=True,timeout=8)
            tag=f'{"KERNEL" if kernel else "host"}:{case}'
            print(f'{"PASS" if result.returncode==0 else "FAIL"} {tag}')
            if result.returncode: fails.append(tag)
assert not fails, fails
print('PASS: local PCM startup and sink lifecycle, 10 cases')
