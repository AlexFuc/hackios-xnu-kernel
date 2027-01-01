#!/usr/bin/env python3
"""Exercise the production EPSS worker's event/periodic control flow against a deterministic host scheduler."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"
source = (DEV / "annibale_epss.c").read_text()

def fn(name, kind):
    a = source.index("\n" + name + "(") + 1
    b = source.index("{", a)
    depth, i = 1, b + 1
    while depth:
        depth += (source[i] == "{") - (source[i] == "}")
        i += 1
    return kind + "\n" + source[a:i] + "\n"

# Constants and state layout come from the real driver, not a duplicate policy.
constants = "\n".join(re.findall(
    r"^#define (?:TICK_MS|DARK_TICK_MS|DAILY_[A-Z_]+|GAMING_[A-Z_]+|BOOST_[A-Z_]+|WI_HINT_[A-Z_]+|"
    r"BATT_[A-Z_]+|PRIME_[A-Z_]+|HOT_TENTHS|RELEASE_TENTHS|CUT_TENTHS|RISE_TICKS|REPORT_MS|TSENS_STALE_MS|EPSS_DOM_[A-Z_]+)\s+.*$",
    source, re.M))
domains = re.search(r"static struct \{\n\tvm_offset_t base;.*?\n\} dom\[EPSS_DOMAINS\];", source, re.S).group()
assert 'uint32_t ceiling_mhz = 0, with_boost = 1, work_events = 0;' in source
assert 'epss_events_enabled = mode == 1 && work_events == 1;' in source
cpu_sensor_table = re.search(r"static const struct \{\n\tvm_offset_t phys;.*?\n\};", source, re.S).group()
assert "} cpu_sensors[]" in cpu_sensor_table
real_hottest = fn("hottest", "static bool").replace("hottest(", "real_hottest(", 1)

harness = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <setjmp.h>
#include <string.h>
#include <stddef.h>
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
#define NS(ms) ((uint64_t)(ms)*NSEC_PER_MSEC)
""" + constants + "\n" + domains + r"""
static uint32_t mode, profile_override;
static bool gaming_mode, epss_governing, epss_events_enabled;
static uint32_t epss_touch_event;
static struct epss_hint_state epss_hints;
static uint64_t epss_hint_gap_abs, epss_hint_age_abs, epss_hint_hold_abs, epss_hint_run_gap_abs;
static uint64_t epss_hints_accepted, epss_early_wakes, epss_early_lifts, epss_hint_thermal_skips;

typedef struct { unsigned num_cpus; struct { uint64_t phys_id; } cpus[8]; } ml_topology_info_t;
static const ml_topology_info_t topology={.num_cpus=1,.cpus={{.phys_id=0}}};
static jmp_buf stop_loop;
static uint64_t now_ns, wait_until, stop_at, touched_at;
static bool dark, fresh, ts_valid, waiting, awoken, before_arm_touch;
static uint32_t event_index, n_events, clear_count, periodic_steps;
static uint64_t first_period, last_period, first_raise, first_drop;
static int32_t ts_temp, batt_temp;
struct fake_event { uint64_t at; uint32_t kind; uint64_t deadline; };
static struct fake_event events[8];

static uint64_t mach_absolute_time(void) { return now_ns; }
static bool annibale_platform_is_waffle(void) { return true; }
static bool annibale_display_is_off(void) { return dark; }
static void nanoseconds_to_absolutetime(uint64_t n, uint64_t *abs) { *abs=n; }
static void absolutetime_to_nanoseconds(uint64_t abs,uint64_t *n) { *n=abs; }
static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }
static bool ml_cpu_idle_time(int cpu,uint64_t *idle) { assert(cpu==0);*idle=now_ns;return true; }
static int32_t annibale_battery_temperature(void) { return batt_temp; }
static bool hottest(int32_t *t, bool *all_fresh) { *t=ts_temp;if(all_fresh)*all_fresh=fresh;return ts_valid; }
static bool adreno8_gpu_gaming_hint(void) { return false; }
static uint64_t annibale_cpufreq_touched(void) { return touched_at; }
static void AnnibaleGPUIdleSpeed(void) { if(!first_period)first_period=now_ns;last_period=now_ns;periodic_steps++; }
static void report(int32_t t,bool valid) { (void)t;(void)valid; }
static thread_t current_thread(void) { return (thread_t)0; }
static void thread_wakeup(event_t e) { assert(e==(event_t)&epss_touch_event);if(waiting)awoken=true; }
static void go(uint32_t d,uint32_t n) {
    assert(n<dom[d].count && n<=dom[d].ceiling && n<=dom[d].limit);
    if(n>dom[d].now && !first_raise)first_raise=now_ns;
    if(n<dom[d].now && !first_drop)first_drop=now_ns;
    dom[d].now=n;
}
""" + fn("batt_temp_valid","static inline bool") + fn("annibale_epss_touch_wakeup","void") + \
    fn("annibale_epss_work_hint","void") + fn("epss_urgent_allowed","static bool") + \
    fn("epss_urgent_lift","static void") + "\n" + cpu_sensor_table + r"""
#define SENSOR_GROUPS (sizeof(cpu_sensors)/sizeof(cpu_sensors[0]))
static uint32_t raw_regs[SENSOR_GROUPS][128];
static vm_offset_t tsens[SENSOR_GROUPS];
static uint32_t rd32(vm_offset_t address) { return *(uint32_t *)address; }
""" + fn("epss_tsens_sample_atomic","static inline bool") + real_hottest + r"""
static void check_thermal_freshness(void) {
    int32_t temp;bool raw;
    now_ns=NS(1000);
    for(unsigned g=0;g<SENSOR_GROUPS;++g) {
        tsens[g]=(vm_offset_t)raw_regs[g];
        for(unsigned t=cpu_sensors[g].first;t<=cpu_sensors[g].last;++t)
            raw_regs[g][0xa0/4+t]=(1u<<21)|(450+t);
    }
    assert(real_hottest(&temp,&raw)&&raw&&temp==464);
    raw_regs[0][0xa0/4+14]=0;now_ns=NS(1050);
    assert(real_hottest(&temp,&raw)&&!raw&&temp==464); /* cache still informs thermal cap */
    now_ns=NS(1201);
    assert(real_hottest(&temp,&raw)&&!raw&&temp==463); /* expired peak no longer returned */
    tsens[1]=0;
    assert(real_hottest(&temp,&raw)&&!raw);
    for(unsigned i=0;i<128;++i)raw_regs[0][i]=0;
    now_ns=NS(1500);
    assert(!real_hottest(&temp,&raw)&&!raw);
}

static void assert_wait_deadline(event_t e,int why,uint64_t deadline) {
    assert(e==(event_t)&epss_touch_event&&why==THREAD_UNINT);
    if(before_arm_touch){
        before_arm_touch=false;touched_at=now_ns;
        /* Interrupt before registration intentionally cannot wake a waiter. */
        assert(!waiting);annibale_epss_touch_wakeup();assert(!awoken);
    }
    wait_until=deadline; waiting=true;awoken=false;
}
static void assert_wait_timeout(event_t e,int why,uint32_t period,uint64_t scale) {
    assert_wait_deadline(e,why,now_ns+period*scale);
}
static void clear_wait(thread_t t,int why) {
    (void)t;assert(why==THREAD_AWAKENED&&waiting);
    waiting=false;awoken=false;clear_count++;
}
static void thread_block(void *ignored) {
    (void)ignored;assert(waiting);
    while(!awoken&&event_index<n_events&&events[event_index].at<=wait_until) {
        struct fake_event e=events[event_index++];
        assert(e.at>=now_ns);
        now_ns=e.at;
        annibale_epss_work_hint(e.kind,e.at-NS(1),e.deadline);
    }
    if(!awoken && wait_until>=stop_at) longjmp(stop_loop,1);
    if(!awoken)now_ns=wait_until;
    waiting=false;awoken=false;
}
""" + fn("governor_thread","static void") + r"""
static void reset(bool enabled,int32_t temp,int32_t battery,bool raw) {
    mode=1;profile_override=0;gaming_mode=false;epss_governing=false;epss_events_enabled=enabled;
    memset(&epss_hints,0,sizeof(epss_hints));memset(dom,0,sizeof(dom));
    epss_hints_accepted=epss_early_wakes=epss_early_lifts=epss_hint_thermal_skips=0;
    now_ns=NS(100);stop_at=NS(130);first_period=last_period=first_raise=first_drop=0;
    touched_at=0;dark=false;fresh=raw;ts_valid=true;waiting=awoken=before_arm_touch=false;
    event_index=0;n_events=2;clear_count=periodic_steps=0;ts_temp=temp;batt_temp=battery;
    events[0]=(struct fake_event){NS(102),0,NS(119)};
    events[1]=(struct fake_event){NS(108),0,NS(125)};
    for(unsigned d=0;d<EPSS_DOMAINS;d++){
        dom[d].usable=dom[d].ours=(d==0||d==2);
        dom[d].count=4;dom[d].limit=dom[d].ceiling=3;dom[d].boost=2;
        dom[d].gaming_floor=dom[d].batt_warm_cap=1;
        for(unsigned i=0;i<4;i++)dom[d].level[i].khz=1000000+i*500000;
    }
}
static void run(void) {
    if(!setjmp(stop_loop))governor_thread(NULL,0);
}
int main(void) {
    check_thermal_freshness();
    reset(false,500,30,true);run();
    assert(!epss_hints_accepted&&!epss_early_wakes&&!epss_early_lifts);
    assert(first_period==NS(115)&&periodic_steps==1&&!first_raise);
    reset(true,500,30,true);run();
    assert(epss_hints_accepted==1&&epss_early_wakes==1&&epss_early_lifts==2);
    assert(first_raise==NS(108)&&first_period==NS(115)&&periodic_steps==1);
    printf("EPSS host event decisions: early %llu ms, normal tick %llu ms (synthetic 7 ms earlier)\n",
        (unsigned long long)(first_raise/NSEC_PER_MSEC),(unsigned long long)(first_period/NSEC_PER_MSEC));

    reset(true,500,30,false);run();
    assert(epss_early_wakes==1&&!epss_early_lifts&&epss_hint_thermal_skips==1&&!first_raise);
    reset(true,500,-273,true);run();
    assert(epss_hint_thermal_skips==1&&!first_raise);
    reset(true,800,30,true);run();
    assert(epss_hint_thermal_skips==1&&!first_raise&&periodic_steps==1&&dom[2].warm_ticks==1);
    reset(true,950,30,true);dom[0].now=3;dom[2].now=3;run();
    assert(epss_hint_thermal_skips==1&&!first_raise&&first_drop==NS(115)&&!dom[0].now&&!dom[2].now);
    reset(true,500,50,true);dom[0].now=3;dom[2].now=3;run();
    assert(epss_hint_thermal_skips==1&&!first_raise&&first_drop==NS(115)&&!dom[0].now&&!dom[2].now);

    reset(true,500,30,true);before_arm_touch=true;n_events=0;run();
    assert(clear_count==1&&epss_early_lifts==2&&first_raise==NS(100)&&first_period==NS(115));
    reset(true,500,30,true);dark=true;stop_at=NS(260);run();
    assert(!epss_hints_accepted&&!epss_early_wakes&&!first_raise&&first_period==NS(250)&&periodic_steps==1);
    puts("PASS: production EPSS worker, deadline/periodic wake race, screen-off and uncached thermal gates");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "epss_events.c"
    exe = Path(tmp) / "epss_events"
    src.write_text(harness)
    for compiler in ("gcc", "clang"):
        subprocess.run([compiler,"-std=c11","-Wall","-Wextra","-Werror","-O1",
            "-fsanitize=address,undefined","-fno-sanitize-recover=all","-I",str(DEV),
            str(src),"-o",str(exe)],check=True)
        subprocess.run([str(exe)],check=True)
