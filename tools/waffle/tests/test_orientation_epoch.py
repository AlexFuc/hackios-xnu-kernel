"""Ordinary orientation sample time, freshness and delivery generation."""
from pathlib import Path
import subprocess
import os
import sys
import tempfile

SRC=Path(os.environ.get("WAFFLE_ORIENTATION_TEST_SOURCE", str(Path(__file__).resolve().parents[1]/"userland/src")))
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
#include <math.h>
#include "waffle_orientation_state.h"
#define NOTIFY_STATUS_OK 0
static int wo_token=8, waffle_orient_token=7, waffle_orient_sample_token=8;
static uint64_t notification, legacy;
static unsigned legacy_posts, sample_posts, sets, lift_resets;
static bool set_fail, read_fail, post_fail;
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
    else if(!strcmp(topic,WAFFLE_ORIENTATION_SAMPLE_NAME)){
        if(post_fail)return 1;
        ++sample_posts;
    }
    else assert(0);
    return 0;
}
"""
new_api="wo_delivery_current(uint64_t generation, struct waffle_orientation_sample *sample)" in reader
adapter = (r"""
static bool delivered(uint64_t generation, struct waffle_orientation_sample sample,
                      struct waffle_orientation_sample *actual) {
    *actual=sample;
    return wo_delivery_current(generation,actual);
}
""" if new_api else r"""
static bool delivered(uint64_t generation, struct waffle_orientation_sample sample,
                      struct waffle_orientation_sample *actual) {
    *actual=sample;
    return wo_delivery_current(generation,sample);
}
""")
code+=helper+invalidate+reader+adapter+r"""
static int failed;
#define CHECK(expr, why) do { if(!(expr)) { fprintf(stderr,"FAIL: %s\n",why); ++failed; } } while(0)
static bool delivery_current(uint64_t generation, struct waffle_orientation_sample sample) {
    struct waffle_orientation_sample actual;
    return delivered(generation,sample,&actual);
}

int main(void){
#ifdef NEW_API
    CHECK(waffle_orientation_gravity_reliable(0,0,1),"static g reliable");
    CHECK(!waffle_orientation_gravity_reliable(0,0,0),"free fall not a new orientation");
    CHECK(!waffle_orientation_gravity_reliable(0,0,2),"severe shake not a new orientation");
    CHECK(!waffle_orientation_gravity_reliable(NAN,0,1),"nonfinite data not a new orientation");
#endif
    struct waffle_orientation_sample first,latest;
    // An old numeric notification is not timestamped and is not valid v2.
    notification=3;
    assert(wo_now()==0);
    waffle_orientation_notify(0,0);
    assert(legacy==0 && (notification&7u)==0);
    waffle_orientation_notify(3,1000);
    assert(legacy==3 && wo_read(&first) && first.ms==1000 && first.orientation==3);
    assert(delivery_current(10,first));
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
    assert(!delivery_current(10,first));
    motion_invalidate(1);
    assert(sample_posts==posts+1); // repeated unknown state need not notify
    now_ms=1010;
    waffle_orientation_notify(3,1010);
    assert(wo_read(&latest) && latest.ms==1010 && latest.epoch!=first.epoch);
    assert(!delivery_current(10,first)); // recovered same direction, old epoch invalid
    assert(delivery_current(10,latest));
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
    assert(wo_now()==0 && !delivery_current(10,first));
    // Same orientation after expiration is a new valid observation.
    waffle_orientation_notify(3,1361);
    assert(sample_posts==posts+1 && wo_read(&latest) && latest.ms==1361);
    first=latest;
    now_ms=1371;
    waffle_orientation_notify(4,1371);
    assert(wo_now()==4 && !delivery_current(10,first));
    assert(wo_read(&latest) && delivery_current(10,latest));
    ++wo_delivery_generation;
    assert(!delivery_current(10,latest) && delivery_current(11,latest));
    // Older samples and future values are not accepted as current.
    waffle_orientation_notify(3,900);
    assert(wo_now()==4);
    notification=waffle_orientation_pack(2,999999,3);
    assert(wo_now()==0);
    now_ms=1372;
    waffle_orientation_notify(4,1372); // throttle; state not overwritten yet
    waffle_orientation_notify(0,0);
    assert((notification&7u)==0 && legacy==0 && wo_now()==0);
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
    assert((waffle_orientation_pack(7,1372,3)&7u)==0);

    /* Real initial handler queue delayed while healthy same direction
     * continues: no further event posts, but a real new timestamp exists. */
    assert(wo_read(&first));
    unsigned before=sample_posts;
    for(unsigned i=1;i<=4;++i){
        now_ms=1372+i*100;
        waffle_orientation_notify(5,now_ms);
    }
    CHECK(sample_posts==before,"healthy same orientation heartbeat does not post");
    CHECK(delivered(11,first,&latest) && latest.ms==now_ms,
          "healthy delayed handler receives actual latest sample even after capture expiry");
    // An old A queued before B and the new A cannot override the new episode.
    assert(wo_read(&first));
    now_ms+=1;
    waffle_orientation_notify(4,now_ms);
    struct waffle_orientation_sample middle;
    assert(wo_read(&middle));
    now_ms+=1;
    waffle_orientation_notify(5,now_ms);
    struct waffle_orientation_sample final;
    assert(wo_read(&final));
    CHECK(delivered(11,final,&latest) && latest.ms==now_ms,"new A delivered");
    CHECK(!delivered(11,middle,&latest),"old B refused");
    CHECK(!delivered(11,first,&latest),"old A from previous direction episode refused");
    now_ms+=251;
    CHECK(!delivered(11,final,&latest),"genuine stopped source expires");
    waffle_orientation_notify(5,now_ms);
    CHECK(!delivered(11,final,&latest),"old sample cannot cross same-direction expiration recovery");
    assert(wo_read(&latest));
    CHECK(delivered(11,latest,&final) && final.ms==now_ms,"recovery delivers true time");
    ++wo_delivery_generation;
    CHECK(!delivered(11,latest,&final),"stopped registration rejected");
    CHECK(delivered(12,latest,&final),"new registration accepts current observation");

    // Transient notification post failure after successful state update
    // cannot lose the one direction event when the next samples are unchanged.
    before=sample_posts;
    post_fail=true;
    now_ms+=10;
    waffle_orientation_notify(6,now_ms);
    CHECK(wo_now()==6 && sample_posts==before,"post failure leaves true observation");
    post_fail=false;
    now_ms+=10;
    waffle_orientation_notify(6,now_ms);
    CHECK(sample_posts==before+1,"retry failed event without forcing an extra direction change");
    now_ms+=100;
    waffle_orientation_notify(6,now_ms);
    CHECK(sample_posts==before+1,"successful post is not repeated on heartbeat");

    // Older successful A still visible while publication service is
    // temporarily unavailable. A real local gap must advance the episode anyway.
    assert(wo_read(&first));
    before=sample_posts;
    set_fail=true;
    motion_invalidate(1);
    CHECK(sample_posts==before,"failed state write cannot post new episode");
    now_ms+=50;
    set_fail=false;
    waffle_orientation_notify(6,now_ms);
    CHECK(wo_read(&latest) && latest.ms==now_ms && latest.epoch!=first.epoch &&
          sample_posts==before+1,"same direction reobserved after failed gap write gets new episode");
    CHECK(!delivered(12,first,&final),"old A rejected after failed gap write then recovery");
    // A→B→A even if B could not update notification state.
    assert(wo_read(&first));
    before=sample_posts;
    set_fail=true;
    now_ms+=1;
    waffle_orientation_notify(5,now_ms);
    CHECK(sample_posts==before,"failed B write cannot publish B event");
    set_fail=false;
    now_ms+=1;
    waffle_orientation_notify(6,now_ms);
    CHECK(wo_read(&latest) && latest.ms==now_ms && latest.epoch!=first.epoch &&
          sample_posts==before+1,"failed intermediate direction still changes A publication episode");
    CHECK(!delivered(12,first,&final),"old A rejected after failed intermediate B write");

#ifdef NEW_API
    uint64_t old_wire=waffle_orientation_pack(2,now_ms,12345), restarted=0;
    bool event=false;
    CHECK(waffle_orientation_next(old_wire,0,0,true,&restarted,&event) &&
          event && (restarted&7u)==0,"startup invalidates prior publisher state");
    CHECK(((restarted>>3)&WO_GENERATION_MASK)==12346,"restart changes publication generation");
    CHECK(waffle_orientation_next(restarted,2,now_ms+1,false,&old_wire,&event) &&
          waffle_orientation_unpack(old_wire,now_ms+1,&latest) && latest.epoch==12347,
          "fresh same-direction producer cannot reuse prior publisher generation");
#endif
    if(!failed) puts("PASS: true orientation sample time, stationary freshness, expiration, publication and registration episodes, post retry, recovery");
    return failed ? 1 : 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe=Path(tmp)/"orientation"
    non_pie=["-fno-pie","-no-pie"] if sys.platform.startswith("linux") else []
    subprocess.run(["cc"]+(["-DNEW_API"] if new_api else [])+["-std=c11","-Wall","-Wextra","-Werror","-fsanitize=address,undefined",
                    *non_pie,"-I",str(SRC),"-x","c","-","-o",str(exe)],
                   input=code,text=True,check=True)
    subprocess.run([str(exe)],check=True)

assert 'waffle_orientation_notify(want, sample_ms);' in publisher
assert 'waffle_orientation_notify(0u, 0u);' in publisher
assert 'initWithOrientation:(int)sample.orientation andTimestamp:(double)sample.ms / 1000.0' in consumer
if new_api:
    assert "wo_delivery_current(generation, &latest)" in consumer
    assert "wo_make(latest)" in consumer
    assert "waffle_orientation_gravity_reliable(gx, gy, gz)" in publisher
