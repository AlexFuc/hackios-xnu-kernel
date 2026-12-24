"""Wave32 S/14 userland ABI and actual consumer-entry host fixtures."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

SRC=Path(__file__).resolve().parents[1]/"userland/src"

class Tests(unittest.TestCase):
    def c(self, text):
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/("test.exe" if os.name=="nt" else "test")
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror","-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer","-fno-pie","-no-pie","-I",str(SRC),"-x","c","-","-lm","-o",str(path)],
                           input=text,text=True,check=True)
            subprocess.run([str(path)],check=True)

    def test_v2_transport_and_clock(self):
        self.c(r'''
#include <assert.h>
#include <math.h>
#include <sys/ioctl.h>
static int fake_io(int,unsigned long,void *);
#define ioctl fake_io
#include "waffle_motion_fifo.h"
static unsigned mode, calls;
static struct wc_timed_sample rec(uint32_t seq,uint64_t raw,uint64_t ap,uint64_t gen,uint64_t flags) {
    return (struct wc_timed_sample){ .sample={.sequence=seq,.received_at=ap},
        .ssc_ticks=raw,.ap_received_at=ap+1000,.generation=gen,.flags=flags };
}
static int fake_io(int f,unsigned long op,void *arg) {
    (void)f; ++calls;
    if (op==ANNIBALE_SENSORS_DRAIN_MOTION_V2) {
        struct wc_timed_drain *d=arg;
        if (mode==3) {errno=EAGAIN;return -1;}
        if (mode==4) {errno=ENOTTY;return -1;}
        if (mode==0) {
            if (d->sensor!=1) return 0;
            assert(!d->since_sequence);
            d->count=4;
            d->samples[0]=rec(1,100000,200000,1,WC_RAW_TIME|WC_AP_TIME|WC_GAP);
            d->samples[1]=rec(2,196000,0,1,WC_RAW_TIME|WC_ANCHOR);
            d->samples[2]=rec(3,292000,300000,1,WC_RAW_TIME|WC_AP_TIME|WC_ANCHOR);
            d->samples[3]=rec(4,388000,290000,1,WC_RAW_TIME|WC_AP_TIME);
            return 0;
        }
        if (mode==1) {
            if (d->sensor!=1) return 0;
            assert(d->since_sequence==4);
            d->count=2; d->dropped=1;
            d->samples[0]=rec(5,10,350000,2,WC_RAW_TIME|WC_AP_TIME|WC_GAP);
            d->samples[1]=rec(6,96010,360000,2,WC_RAW_TIME|WC_AP_TIME);
            return 0;
        }
        if (mode==2) {
            if (d->sensor==0) {
                d->count=1; d->samples[0]=rec(1,2000000,400000,3,3);
            } else if (d->sensor==1) {
                d->count=2;
                d->samples[0]=rec(7,200010,370000,2,3);
                d->samples[1]=rec(8,10000,390000,3,3|WC_GAP);
            }
            return 0;
        }
        if (mode==5) {
            if (d->sensor!=1) return 0;
            assert(d->since_sequence==8);
            d->count=4;
            d->samples[0]=rec(9,106000,395000,3,3);
            d->samples[1]=rec(10,100000,400000,3,3); /* raw regression, invalidates */
            d->samples[2]=rec(11,0,405000,3,WC_GAP); /* arrival is not sample time */
            d->samples[3]=rec(12,300000,410000,3,3|WC_GAP);
            return 0;
        }
        if (mode==6) {
            if(d->sensor!=1) return 0;
            unsigned at=d->since_sequence?d->since_sequence-100:0;
            assert(at<=64);
            d->count=64-at<32?64-at:32;
            for(unsigned j=0;j<d->count;j++)
                d->samples[j]=rec(101+at+j,96000*(1+at+j),100000*(1+at+j),4,3);
            return 0;
        }
        assert(0);
    }
    assert(op==ANNIBALE_SENSORS_DRAIN_MOTION_V1);
    struct wc_drain *d=arg;
    d->count=2;
    for(unsigned j=0;j<2;j++) {
        d->samples[j].sequence=1+j;
        d->samples[j].received_at=1000+100*j+d->sensor;
    }
    return 0;
}
int main(void) {
    struct wc_timed_reader r={0};
    struct wc_timed_window rows[3]; unsigned ix[3]={0}; bool reopen;
    struct wc_timed_event e;
    assert(wc_timed_read(3,&r,rows,&reopen)==7 && !reopen && r.mode==WC_V2 && r.generation==1);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.ap_valid && e.discontinuity && e.dt==0);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.raw_valid && !e.ap_valid && e.anchor_changed && !e.sample.received_at);
    assert(fabs(e.dt-.005)<1e-12);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.ap_valid && fabs(e.dt-.005)<1e-12);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.raw_valid && !e.ap_valid && fabs(e.dt-.005)<1e-12);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==-1 && r.cursor[1]==4);
    mode=1; memset(ix,0,sizeof(ix));
    assert(wc_timed_read(3,&r,rows,&reopen)==7 && r.generation==2);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.ap_valid && e.dt==0 && e.discontinuity);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && fabs(e.dt-.005)<1e-12);
    mode=2; memset(ix,0,sizeof(ix));
    assert(wc_timed_read(3,&r,rows,&reopen)==7 && r.generation==3);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.sample.sequence==8 && e.dt==0);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==0 && e.sample.sequence==1 && e.dt==0);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==-1);
    mode=5; memset(ix,0,sizeof(ix));
    assert(!wc_timed_read(3,&r,rows,&reopen));
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.ap_valid && e.dt>.004);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && !e.raw_valid && !e.ap_valid && e.discontinuity);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && !e.raw_valid && !e.ap_valid && e.discontinuity);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && e.ap_valid && e.dt==0);
    mode=3; calls=0; struct wc_timed_reader probe={0};
    assert(!wc_timed_read(3,&probe,rows,&reopen) && !reopen && probe.mode==WC_TRY_V2 && calls==3);
    mode=4; calls=0;
    assert(!wc_timed_read(3,&probe,rows,&reopen) && !reopen && probe.mode==WC_V1 && calls==4);
    memset(ix,0,sizeof(ix));
    assert(wc_timed_next(&probe,rows,ix,1,1,&e)==0 && e.ap_valid && !e.v2 && e.dt==0);
    assert(wc_timed_next(&probe,rows,ix,1,1,&e)==1 && e.ap_valid && !e.v2);
    assert(wc_timed_next(&probe,rows,ix,1,1,&e)==2 && e.ap_valid && !e.v2);
    assert(wc_timed_next(&probe,rows,ix,1,1,&e)==0 && fabs(e.dt-1e-7)<1e-15);
    mode=6; calls=0; struct wc_timed_reader batch={0}; memset(ix,0,sizeof(ix));
    assert(wc_timed_read(3,&batch,rows,&reopen)==7 && rows[1].count==64 && calls==4);
    unsigned count=0;
    while(wc_timed_next(&batch,rows,ix,1,1,&e)>=0) {
        if(count) assert(fabs(e.dt-.005)<1e-12);
        count++;
    }
    assert(count==64 && batch.cursor[1]==164);
    /* Overwrite between pages must reset at the actual sequence gap, not
       only the first sample of the independently collected two-page batch. */
    memset(rows,0,sizeof(rows)); memset(ix,0,sizeof(ix));
    rows[1].count=2;
    rows[1].samples[0]=rec(165,65*96000,6500000,4,3);
    rows[1].samples[1]=rec(168,68*96000,6800000,4,3);
    assert(wc_timed_next(&batch,rows,ix,1,1,&e)==1 && e.dt>.004 && !e.discontinuity);
    assert(wc_timed_next(&batch,rows,ix,1,1,&e)==1 && e.dt==0 && e.discontinuity);
}
''')

    def test_compass_actual_consumer_raw_gap_and_remap(self):
        full=(SRC/"waffle_compass26.c").read_text(encoding="utf8")
        filter=full[full.index("/* BEGIN WC_VECTOR_FILTER"):full.index("/* END WC_VECTOR_FILTER */")]
        consume=full[full.index("static void\nwc_invalidate_motion_locked("):full.index("static void *\nwc_reader_thread(")]
        self.c(r'''
#include <assert.h>
#include <math.h>
#include <string.h>
#include "waffle_motion_fifo.h"
static bool g_has_accel,g_has_gyro,g_has_mag,g_gyro_unmapped,g_heading_init;
static uint64_t g_accel_ts,g_gyro_ts,g_mag_ts,g_fused_ts,g_motion_epoch,g_stream_epoch[3];
static double g_ax,g_ay,g_az,g_gx,g_gy,g_gz,g_mx,g_my,g_mz;
'''+filter+consume+r'''
int main(void) {
    double a[3]={0,0,9.81}, m[3]={0,40,0}, w[3]={0,0,1};
    struct wc_timed_event e={.ap_valid=true,.raw_valid=true,.v2=true};
    e.sample.received_at=1000;
    assert(wc_consume_motion_locked(0,&e,a,10.0));
    assert(wc_consume_motion_locked(2,&e,m,10.0));
    assert(g_vectors.ready && g_vectors.valid);
    e.sample.received_at=1100;
    assert(wc_consume_motion_locked(1,&e,w,10.1));
    assert(g_fused_ts==1100 && !g_gyro_unmapped);
    double x=g_vectors.field[0];
    e.sample.received_at=0; e.ap_valid=false; e.dt=.05;
    assert(!wc_consume_motion_locked(1,&e,w,0));
    assert(g_fused_ts==0 && g_gyro_ts==0 && g_gyro_unmapped && !g_has_gyro);
    assert(g_vectors.last_gyro==10.1 && g_vectors.field[0]>x+1.5);
    x=g_vectors.field[0];
    e.ap_valid=true; e.sample.received_at=1200; e.dt=.005;
    assert(wc_consume_motion_locked(1,&e,w,10.101)); /* raw delta 5ms, AP delta 1ms */
    assert(g_fused_ts==1200 && g_gyro_ts==1200 && !g_gyro_unmapped);
    assert(g_vectors.field[0]>x+.18 && g_vectors.field[0]<x+.25);
    uint64_t epoch=g_motion_epoch;
    e.sample.received_at=1300; e.dt=.4;
    assert(wc_consume_motion_locked(1,&e,w,10.5));
    assert(g_motion_epoch>epoch && !g_vectors.ready && !g_vectors.valid && !g_has_accel);
    wc_invalidate_motion_locked(7);
    assert(!g_fused_ts && !g_vectors.ready && !g_vectors.valid && !g_has_accel && !g_has_mag);
}
''')

    def test_fusion_uses_measured_time_not_clamp(self):
        full=(SRC/"waffle_accel.c").read_text(encoding='utf8')
        structs=full[full.index('struct __attribute__((packed)) waffle_spu_fusion_report_v3'):full.index('struct waffle_accel_service')]
        funcs=full[full.index('static void\nwaffle_fusion6_init('):full.index('static IOHIDEventRef\nmake_orientation_event(')]
        self.c(r'''
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <string.h>
#include <assert.h>
'''+structs+funcs+r'''
int main(void) {
    struct waffle_fusion6_state st; struct waffle_spu_fusion_report_v3 rep;
    waffle_fusion6_init(&st);
    waffle_fusion6_feed_accel(&st,0,0,-1);
    waffle_fusion6_step_gyro(&st,0,0,1,.0001f,false,&rep);
    assert(rep.qz>.00004f && rep.qz<.00006f);
    float qz=rep.qz;
    waffle_fusion6_step_gyro(&st,0,0,1,.08f,false,&rep);
    assert(rep.qz-qz>.039f && rep.qz-qz<.041f); /* old .05s clamp fails */
    qz=st.qz; waffle_fusion6_step_gyro(&st,0,0,1,0,false,&rep);
    assert(st.qz==qz);
}
''')


    def test_hid_publish_real_entry_and_stale_cache(self):
        full=(SRC/"waffle_accel.c").read_text(encoding='utf8')
        structs=full[full.index('struct __attribute__((packed)) waffle_spu_fusion_report_v3'):full.index('struct waffle_accel_service')]
        funcs=full[full.index('static void\nwaffle_fusion6_init('):full.index('static IOHIDEventRef\nmake_orientation_event(')]
        recent=full[full.index('static bool\nmotion_ts_recent('):full.index('static IOHIDEventRef\naccel_copy_event(')]
        gyro=full[full.index('static void\npublish_gyro('):full.index('static void\npublish_mag(')]
        self.c(r'''
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include "waffle_motion_fifo.h"
typedef void *IOHIDEventSystemClientRef;
typedef void *IOHIDEventRef;
typedef void *IOHIDServiceClientRef;
typedef int Boolean;
typedef long CFIndex;
#define CFSTR(s) (s)
#define HID_PAGE_APPLE_VENDOR 0xff00
#define HID_USAGE_APPLE_GYRO 9
#define HID_PAGE_APPLE_SENSOR 0xff0c
#define HID_USAGE_APPLE_FUSION 5
#define FIELD_IS_BUILT_IN 4
static IOHIDServiceClientRef g_gyro_service=(void *)1,g_fusion_service=(void *)1;
static bool opt_swap_xy;
static int opt_sign_x=1,opt_sign_y=1,opt_sign_z=1;
static uint64_t last_sample_ts,last_gyro_ts;
static double last_ax,last_ay,last_az=-1,last_gx,last_gy,last_gz;
static struct { unsigned numer,denom; } g_timebase={1,1};
static int accel_state_lock;
#define pthread_mutex_lock(m) ((void)(m))
#define pthread_mutex_unlock(m) ((void)(m))
static unsigned sends;
static uint64_t sent;
static IOHIDServiceClientRef register_simple_sensor_service(void *c,const char *role,const char *n,int page,int usage,int period)
{ (void)c;(void)role;(void)n;(void)page;(void)usage;(void)period;return (void*)1; }
static IOHIDEventRef make_gyro_event(uint64_t ts,double x,double y,double z)
{ (void)x;(void)y;(void)z;assert(ts);sent=ts;return (void *)1; }
static IOHIDEventRef make_fusion(void *c,uint64_t ts,unsigned p,unsigned u,unsigned v,const uint8_t *data,CFIndex n,unsigned opt)
{ (void)c;(void)p;(void)u;(void)v;(void)data;(void)n;(void)opt;assert(ts);sent=ts;return (void *)1; }
static IOHIDEventRef (*fn_hid_vendor_create)(void *,uint64_t,unsigned,unsigned,unsigned,const uint8_t*,CFIndex,unsigned)=make_fusion;
static Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef s,IOHIDEventRef e)
{ (void)s;(void)e;++sends;return 1; }
static void IOHIDEventSetIntegerValue(IOHIDEventRef e,int field,int v){(void)e;(void)field;(void)v;}
#define CFRelease(e) ((void)(e))
static void accel_say(const char *fmt, ...) {(void)fmt;}
static bool hid_due(unsigned k,uint64_t ts){(void)k;assert(ts);return true;}
'''+structs+r'''
static struct waffle_fusion6_state g_fusion6;
static bool g_fusion_clock_unmapped;
'''+funcs+recent+gyro+r'''
int main(void) {
 waffle_fusion6_init(&g_fusion6);
 waffle_fusion6_feed_accel(&g_fusion6,0,0,-1);
 last_sample_ts=1000000000;
 struct wc_timed_event e={.raw_valid=true,.v2=true,.dt=.005};
 e.sample.sensor_xyz_milli[2]=1000;
 publish_gyro(NULL,&e);
 assert(sends==0 && last_gyro_ts==0 && g_fusion_clock_unmapped);
 assert(g_fusion6.qz>.0024f && g_fusion6.qz<.0026f);
 e.ap_valid=true; e.sample.received_at=1005000000;
 publish_gyro(NULL,&e);
 assert(sends==2 && sent==1005000000 && !g_fusion_clock_unmapped);
 assert(g_fusion6.qz>.0049f && g_fusion6.qz<.0051f);
 assert(motion_ts_recent(100,250000100,250e6));
 assert(!motion_ts_recent(100,250000101,250e6));
 assert(!motion_ts_recent(101,100,250e6));
 assert(!motion_ts_recent(0,100,250e6));
}
''')

if __name__=="__main__":
    unittest.main(verbosity=2)
