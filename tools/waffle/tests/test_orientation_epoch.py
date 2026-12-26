"""Ordinary orientation sample time, freshness and delivery generation."""
from pathlib import Path
import subprocess
import tempfile

SRC=Path(__file__).resolve().parents[1]/"userland/src"
publisher=(SRC/"waffle_accel.c").read_text(encoding="utf8")
consumer=(SRC/"waffle_orient.m").read_text(encoding="utf8")

def extract(text,start,stop):
    i=text.index(start)
    return text[i:text.index(stop,i)]

invalidate=extract(publisher,"static void\nmotion_invalidate(","/* Serial ownership;")
reader=extract(consumer,"static uint64_t\nwo_now_ms(","static id\nwo_make(")
helper=extract(publisher,"static void\nwaffle_orientation_notify(","static void\npublish_accel(")
code=r"""
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include "waffle_orientation_state.h"
#define NOTIFY_STATUS_OK 0
static int wo_token=8, waffle_orient_token=7, waffle_orient_sample_token=8;
static uint64_t notification, legacy;
static unsigned legacy_posts, sample_posts, sets, lift_resets;
static bool set_fail, read_fail;
static int accel_state_lock;
static uint32_t current_orient=3, candidate_orient=4, candidate_streak=1;
static uint64_t last_sample_ts=1000,last_gyro_ts=1000,last_mag_ts=1000;
static struct F{uint64_t seq;bool has_accel;}g_fusion6={55,true};
static bool g_fusion_clock_unmapped;
static struct {uint32_t numer,denom;} wo_timebase={1,1};
static uint64_t wo_delivery_generation=10, now_ms=1000;
static uint64_t mach_absolute_time(void){return now_ms * 1000000ULL;}
static void lift_invalidate(void){++lift_resets;}
static void pthread_mutex_lock(int *l){assert(!*l);*l=1;}
static void pthread_mutex_unlock(int *l){assert(*l);*l=0;}
static void waffle_fusion6_init(struct F *f){memset(f,0,sizeof *f);}
static int notify_get_state(int tok,uint64_t *s){
    assert(tok==8);if(read_fail)return 1;*s=notification;return 0;
}
static int notify_set_state(int tok,uint64_t s){
    assert(tok==7||tok==8);assert(!accel_state_lock);++sets;
    if(set_fail) return 1;
    if(tok==7) legacy=s;else notification=s;return 0;
}
static int notify_post(const char *topic){
    assert(!accel_state_lock);
    if(!strcmp(topic,WAFFLE_ORIENTATION_NAME))++legacy_posts;
    else if(!strcmp(topic,WAFFLE_ORIENTATION_SAMPLE_NAME))++sample_posts;
    else assert(0);
    return 0;
}
"""
code+=helper+invalidate+reader+r"""
int main(void){
    struct waffle_orientation_sample first,latest;
    // An old numeric notification is not timestamped and is not valid v2.
    notification=3;
    assert(wo_now()==0);
    waffle_orientation_notify(0,0);
    assert(legacy==0 && notification==0);
    waffle_orientation_notify(3,1000);
    assert(legacy==3 && wo_read(&first) && first.ms==1000 && first.orientation==3);
    assert(wo_delivery_current(10,first));
    unsigned posts=sample_posts, initial_sets=sets;
    motion_invalidate(2);
    assert(last_gyro_ts==0 && wo_now()==3 && current_orient==3 && sample_posts==posts);
    motion_invalidate(4);
    assert(last_mag_ts==0 && wo_now()==3 && current_orient==3 && sample_posts==posts);
    motion_invalidate(1);
    assert(last_sample_ts==0 && current_orient==0 && !candidate_orient && !candidate_streak);
    assert(g_fusion6.seq==55 && lift_resets==1);
    fprintf(stderr,"after real accel epoch loss: cache=%u private notification=%d\n",current_orient,wo_now());
    assert(wo_now()==0 && legacy==0 && sample_posts==posts+1);
    assert(!wo_delivery_current(10,first));
    motion_invalidate(1);
    assert(sample_posts==posts+1); // repeated unknown state need not notify
    now_ms=1010;
    waffle_orientation_notify(3,1010);
    assert(wo_read(&latest) && latest.ms==1010 && latest.epoch!=first.epoch);
    assert(!wo_delivery_current(10,first)); // recovered same direction, old epoch invalid
    assert(wo_delivery_current(10,latest));
    first=latest;
    posts=sample_posts;initial_sets=sets;
    now_ms=1090;
    waffle_orientation_notify(3,1090);
    assert(sample_posts==posts && sets==initial_sets);
    now_ms=1110;
    waffle_orientation_notify(3,1110);
    assert(sample_posts==posts && sets==initial_sets+1);
    assert(wo_read(&latest) && latest.ms==1110); // actual newer stationary sample, not a new event
    // Poll/read does not make old state new when producer stops.
    now_ms=1361;
    assert(wo_now()==0 && !wo_delivery_current(10,first));
    // Same orientation after expiration is a new valid observation.
    waffle_orientation_notify(3,1361);
    assert(sample_posts==posts+1 && wo_read(&latest) && latest.ms==1361);
    first=latest;
    now_ms=1371;
    waffle_orientation_notify(4,1371);
    assert(wo_now()==4 && !wo_delivery_current(10,first));
    assert(wo_read(&latest) && wo_delivery_current(10,latest));
    ++wo_delivery_generation;
    assert(!wo_delivery_current(10,latest) && wo_delivery_current(11,latest));
    // Older samples and future values are not accepted as current.
    waffle_orientation_notify(3,900);
    assert(wo_now()==4);
    notification=waffle_orientation_pack(2,999999,3);
    assert(wo_now()==0);
    now_ms=1372;
    waffle_orientation_notify(4,1372); // throttle; state not overwritten yet
    waffle_orientation_notify(0,0);
    assert(notification==0 && legacy==0 && wo_now()==0);
    posts=sample_posts;
    set_fail=true;
    waffle_orientation_notify(5,1372);
    assert(sample_posts==posts && wo_now()==0);
    set_fail=false;
    waffle_orientation_notify(5,1372);
    assert(sample_posts==posts+1 && wo_now()==5);
    read_fail=true;
    assert(wo_now()==0);
    read_fail=false;
    assert(waffle_orientation_pack(7,1372,3)==0);
    puts("PASS: true orientation sample time, stationary freshness, expiration, epoch, generation, recovery");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe=Path(tmp)/"orientation"
    subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror","-fsanitize=address,undefined",
                    "-fno-pie","-no-pie","-I",str(SRC),"-x","c","-","-o",str(exe)],
                   input=code,text=True,check=True)
    subprocess.run([str(exe)],check=True)

assert 'waffle_orientation_notify(want, sample_ms);' in publisher
assert 'waffle_orientation_notify(0u, 0u);' in publisher
assert 'initWithOrientation:(int)sample.orientation andTimestamp:(double)sample.ms / 1000.0' in consumer
assert consumer.count('if (wo_delivery_current(generation, sample))') == 2
