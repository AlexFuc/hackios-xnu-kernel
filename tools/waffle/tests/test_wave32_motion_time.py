"""Wave32 S/14 userland ABI and actual consumer-entry host fixtures."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import unittest

SRC=Path(__file__).resolve().parents[1]/"userland/src"

class Tests(unittest.TestCase):
    def c(self, text):
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/("test.exe" if os.name=="nt" else "test")
            # Linux non-PIE avoids unreliable ASan shadow mapping. Apple's
            # arm64 macOS linker rejects the unused -no-pie under -Werror.
            # Keep both sanitizers and all warnings enabled on both hosts.
            non_pie = ["-fno-pie", "-no-pie"] if sys.platform.startswith("linux") else []
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror","-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer",*non_pie,"-I",str(SRC),"-x","c","-","-lm","-o",str(path)],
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
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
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
    /* Losing one AP mapping must suppress publication without forcing
       the next noisy magnetic sample to replace the entire prediction. */
    x=g_vectors.field[0];
    e.ap_valid=false; e.sample.received_at=0; e.dt=.02;
    assert(!wc_consume_motion_locked(2,&e,m,0));
    assert(!g_has_mag && !g_mag_ts && !g_fused_ts);
    e.dt=.005;
    assert(!wc_consume_motion_locked(0,&e,a,0));
    assert(!g_has_accel && !g_accel_ts && !g_fused_ts);
    e.ap_valid=true; e.sample.received_at=1250;
    assert(wc_consume_motion_locked(0,&e,a,10.106));
    double disturbed[3]={-40,0,0};
    assert(wc_consume_motion_locked(2,&e,disturbed,10.107));
    assert(g_vectors.valid && fabs(g_vectors.field[0]-x)<.2);
    struct wc_vectors desk=g_vectors;
    desk.quiet_time=.5;
    double bias[3]={0,0,-.003};
    wc_predict_unmapped(&desk,bias,.005);
    assert(desk.quiet_time==.5 && desk.field[0]==g_vectors.field[0]);
    wc_predict_unmapped(&desk,w,.005);
    assert(!desk.quiet_time && desk.field[0]>g_vectors.field[0]+.15);
    desk.quiet_time=.5;
    for(int i=0;i<11;i++) wc_predict_unmapped(&desk,bias,.005);
    assert(!desk.quiet_time && desk.last_gyro==g_vectors.last_gyro);
    e.ap_valid=false; e.sample.received_at=0; e.dt=.1;
    assert(!wc_consume_motion_locked(2,&e,m,0));
    assert(!g_vectors.valid && !g_vectors.magnetic && !g_fused_ts);
    e.ap_valid=true;
    uint64_t epoch=g_motion_epoch;
    e.sample.received_at=1300; e.dt=.4;
    assert(wc_consume_motion_locked(1,&e,w,10.5));
    assert(g_motion_epoch>epoch && !g_vectors.ready && !g_vectors.valid && !g_has_accel);
    wc_invalidate_motion_locked(7);
    assert(!g_fused_ts && !g_vectors.ready && !g_vectors.valid && !g_has_accel && !g_has_mag);
    // Also exercise the display-only raw-interval consumer extracted above:
    // 1s of stationary bias cannot spend any gyro travel on a magnetic jump.
    // A genuine 0.5 degree/s turn through the next 1s AP mapping gap can.
    struct wc_vectors az={.last=20,.last_gyro=20,.up={0,0,1}};
    double heading=wc_display_azimuth(&az,.2);
    for(int i=0;i<200;i++) wc_predict_unmapped(&az,bias,.005);
    az.last=az.last_gyro=21;
    assert(fabs(wc_display_azimuth(&az,1.2)-heading)<1e-8);
    double slow[3]={0,0,-M_PI/360};
    for(int i=0;i<200;i++) wc_predict_unmapped(&az,slow,.005);
    az.last=az.last_gyro=22;
    assert(fabs(wc_display_azimuth(&az,heading+M_PI/360)-heading-M_PI/360)<1e-8);
}
''')

    def test_compass_publication_continuity(self):
        """Real consumer + ENU + CoreLocation publication with synthetic timing gaps.

        The desk-scale vectors are rounded examples of the observed Wave61
        sensor ranges, not replayed or time-correlated device records.
        """
        full=(SRC/"waffle_compass26.c").read_text(encoding="utf8")
        filter=full[full.index("/* BEGIN WC_VECTOR_FILTER"):full.index("/* END WC_VECTOR_FILTER */")]
        enu=full[full.index("static bool\nwc_compute_enu_locked("):full.index("static bool\nwc_recent(")]
        fill=full[full.index("static bool\nwc_recent("):full.index("static void\nwc_orient_heading(")]
        consume=full[full.index("static void\nwc_invalidate_motion_locked("):full.index("static void *\nwc_reader_thread(")]
        abi=full[full.index("struct waffle_cl_client_heading {"):full.index("static const char *g_prog")]
        harness=r'''
#include <assert.h>
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <string.h>
#include <stdio.h>
#include "waffle_motion_fifo.h"
static bool g_has_accel,g_has_gyro,g_has_mag,g_gyro_unmapped,g_heading_init;
static bool g_heading_pending,g_heading_bridge_live;
static uint64_t g_accel_ts,g_gyro_ts,g_mag_ts,g_fused_ts,g_motion_epoch,g_stream_epoch[3];
static double g_ax,g_ay,g_az,g_gx,g_gy,g_gz,g_mx,g_my,g_mz;
static double g_smooth_sin=0, g_smooth_cos=1;
static uint64_t fake_now;
static uint64_t mach_absolute_time(void) { return fake_now; }
static double wc_ticks_to_sec(uint64_t t) { return (double)t/1000000.; }
static double CFAbsoluteTimeGetCurrent(void) { return 1000. + wc_ticks_to_sec(fake_now); }
'''+abi+filter+enu+fill+consume+r'''
static const double a[3]={-.05,.24,9.89}, desk[3]={0,.002,-.003};
static const double m0[3]={17.6,-18.9,-34.4}, noisy[3]={16.3,-20.8,-34.4};
static const double slow[3]={0,0,M_PI/360.};
static void emit(unsigned k, const double value[3], bool mapped, double dt) {
    struct wc_timed_event e={.ap_valid=mapped,.raw_valid=true,.v2=true,.dt=dt};
    e.sample.received_at=mapped?fake_now:0;
    assert(wc_consume_motion_locked(k,&e,value,mapped?wc_ticks_to_sec(fake_now):0)==mapped);
}
static bool heading(double *out) {
    struct waffle_cl_client_heading ch;
    g_heading_pending=true;
    bool ok=wc_fill_heading_locked(&ch);
    if(ok) { *out=ch.magneticHeading; assert(ch.trueHeading==-1.); }
    return ok;
}
static bool device_motion(void) {
    struct waffle_cm_device_motion_arg dm;
    struct waffle_cm_device_motion_internal_arg dmi;
    uint64_t ts=0;
    bool ok=wc_fill_dm_locked(&dm,&dmi,&ts);
    if(ok) {
        double n=dm.quaternion.w*dm.quaternion.w+dm.quaternion.x*dm.quaternion.x+
            dm.quaternion.y*dm.quaternion.y+dm.quaternion.z*dm.quaternion.z;
        assert(fabs(n-1.)<1e-8 && ts==g_fused_ts);
    }
    return ok;
}
static double diff(double a0,double a1) { return fabs(remainder(a0-a1,360.)); }
static void setup(void) {
    fake_now=10000000;
    emit(0,a,true,0);
    emit(1,desk,true,0);
    emit(2,m0,true,0);
    double h=0;
    assert(heading(&h));
    for (unsigned i=1;i<=200;++i) {
        fake_now+=5000;
        emit(0,a,true,.005);
        emit(1,desk,true,.005);
        if(i%4==0) emit(2,m0,true,.02);
        assert(heading(&h));
    }
    assert(g_vectors.still_time>=.2);
}
static void rotate_field(double m[3],double radians) {
    m[0]=cos(radians)*m0[0]+sin(radians)*m0[1];
    m[1]=cos(radians)*m0[1]-sin(radians)*m0[0];
    m[2]=m0[2];
}
static void mag_publication_gap(const double gyro[3],const double m[3],unsigned ticks) {
    double h=0;
    for(unsigned i=1;i<=ticks;++i) {
        fake_now+=5000;
        emit(0,a,true,.005);
        emit(1,gyro,true,.005);
        if(i%4==1) emit(2,m0,false,.02);
        assert(!heading(&h));
    }
    emit(2,m,true,.02);
}
int main(void) {
    setup();
    double previous=0., h=0.;
    assert(heading(&previous));
    switch(TEST_ID) {
    case 1:  /* continuous gyro; absence of mapped mag alone pauses publication */
        mag_publication_gap(desk,noisy,160);
        assert(heading(&h));
        fprintf(stderr,"stationary mag gap: old %.3f -> %.3f (%.3f deg)\n",previous,h,diff(previous,h));
        assert(diff(previous,h)<.1);
        break;
    case 2:  /* accel-only fault must invalidate gravity, not erase independent gyro history */
        wc_invalidate_motion_locked(1u);
        assert(!heading(&h));
        fake_now+=5000;
        emit(1,desk,true,.005);
        emit(0,a,true,0);
        emit(2,noisy,true,.02);
        assert(heading(&h));
        fprintf(stderr,"accel-only gap: old %.3f -> %.3f (%.3f deg)\n",previous,h,diff(previous,h));
        assert(diff(previous,h)<.1);
        break;
    case 3:  /* gyro was observed but is now stale: no freshly labelled magnetic jump */
        for(unsigned i=1;i<=20;++i) {
            fake_now+=20000;
            emit(0,a,true,.02);
            emit(2,noisy,true,.02);
        }
        assert(!heading(&h) && !device_motion());
        break;
    case 4: {  /* genuine 0.5 degree/s motion across publication gap remains responsive */
        double rotated[3];
        rotate_field(rotated,slow[2]*.8);
        mag_publication_gap(slow,rotated,160);
        assert(heading(&h));
        fprintf(stderr,"slow turn: old %.3f -> %.3f (%.3f deg)\n",previous,h,diff(previous,h));
        assert(diff(previous,h)>.25 && diff(previous,h)<.55);
        assert(device_motion());
        break;
    }
    case 5:  /* hard gyro gap invalidates continuity; reacquire fresh attitude, not freeze */
        wc_invalidate_motion_locked(3u);
        assert(!heading(&h));
        fake_now+=400000;
        emit(1,desk,true,.4);
        emit(0,a,true,0);
        emit(2,noisy,true,0);
        assert(heading(&h));
        assert(diff(previous,h)>2.);
        break;
    case 6:  /* no observed gyro in fresh epoch: legitimate mag+accel heading fallback */
        wc_invalidate_motion_locked(7u);
        fake_now+=5000;
        emit(0,a,true,0);
        emit(2,noisy,true,0);
        assert(heading(&h) && diff(previous,h)>2.);
        assert(!device_motion());
        break;
    case 7: { /* alternating AP-only outages keep mapped gaps individually short */
        for (unsigned i=1;i<=160;++i) {
            unsigned phase=i/20;
            fake_now+=5000;
            /* Each accel AP gap is <=105ms; gyro remains mapped throughout. */
            emit(0,a,phase%2==1 || i==160,.005);
            emit(1,desk,true,.005);
            if(i==120) emit(2,m0,true,.02);
            else if(i==140) emit(2,m0,false,.1);
            else if(i==160) emit(2,noisy,true,.1);
            else if(i%4==0 && i<120) emit(2,m0,phase%2==0,.02);
            /* The final mag raw/mapped gaps (100/200ms) fit observed maxima.
               Before resumption neither required stream is simultaneously fresh. */
            if(i<160) assert(!heading(&h));
        }
        assert(heading(&h));
        fprintf(stderr,"alternating short AP outages: old %.3f -> %.3f (%.3f deg)\n",previous,h,diff(previous,h));
        assert(diff(previous,h)<.1);
        break;
    }
    default: assert(0);
    }
    return 0;
}
'''
        for n in range(1,8):
            with self.subTest(scenario=n):
                self.c("#define TEST_ID %d\n"%n+harness)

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

    def test_compass_no_dummy_north_leak(self):
        full = (SRC / "waffle_compass26.c").read_text(encoding="utf8")
        s_evt = full.index("static void\nwc_cl_on_evt(")
        on_evt = full[s_evt:full.index("\n}\n", s_evt) + 3]
        s_get = full.index("static id\nwc_cl_get(")
        cl_get = full[s_get:full.index("\n}\n", s_get) + 3]
        self.c(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef void *id;
typedef void *SEL;
struct waffle_cl_client_heading { double magneticHeading; };
static bool g_heading_abi_ok = true;
static bool g_gyro_unmapped = true;
static bool g_has_mag = false;
static bool g_heading_bridge_live = false;
static bool g_sensors_readable_cached = false;
static uint64_t g_fused_ts = 0, g_mag_ts = 0;
static struct { bool valid; double magnetic; } g_vectors = { false, 0.0 };
static int g_lock;
#define os_unfair_lock_lock(l) ((void)(l))
#define os_unfair_lock_unlock(l) ((void)(l))
#define WC_MAX_MGRS 2
static struct { uintptr_t key; bool has_heading; struct waffle_cl_client_heading latest; } g_cl_mgrs[WC_MAX_MGRS];
static unsigned orig_evt_calls, orig_get_calls, alloc_calls;
static double last_alloc_heading = -1.0;
static void fake_orig_evt(id self, SEL cmd, id evt) { (void)self; (void)cmd; (void)evt; orig_evt_calls++; }
static id fake_orig_get(id self, SEL cmd) { (void)self; (void)cmd; orig_get_calls++; return (id)0xdead; }
static void (*g_orig_cl_on_evt)(id, SEL, id) = fake_orig_evt;
static id (*g_orig_cl_get)(id, SEL) = fake_orig_get;
static double wc_ticks_to_sec(uint64_t t) { return (double)t; }
static bool wc_recent(double t, double s) { (void)t; (void)s; return false; }
static bool wc_fill_heading_locked(struct waffle_cl_client_heading *ch) { (void)ch; return false; }
static void wc_orient_heading(id self, struct waffle_cl_client_heading *ch) { (void)self; (void)ch; }
static id wc_alloc_heading_obj(const struct waffle_cl_client_heading *ch) { alloc_calls++; last_alloc_heading = ch->magneticHeading; return (id)0xcafe; }
static id fake_msg_send(id obj, SEL s) { (void)s; return obj; }
#define objc_msgSend fake_msg_send
#define sel_registerName(x) ((SEL)(x))
#define nil NULL
''' + on_evt + "\n" + cl_get + r'''
int main(void) {
    id mgr = (id)0x1234;
    /* Without bridge live or readable sensors, passthrough still works. */
    wc_cl_on_evt(mgr, NULL, NULL);
    assert(orig_evt_calls == 1);
    assert(wc_cl_get(mgr, NULL) == (id)0xdead && orig_get_calls == 1);
    /* Armed on readable sensors before first heading: suppress dummy 0.0 and return nil. */
    g_cl_mgrs[0].key = (uintptr_t)mgr;
    g_sensors_readable_cached = true;
    wc_cl_on_evt(mgr, NULL, NULL);
    assert(orig_evt_calls == 1);
    assert(wc_cl_get(mgr, NULL) == NULL && orig_get_calls == 1 && alloc_calls == 0);
    /* Bridge live with cached heading: suppress dummy 0.0 and return cached real heading. */
    g_sensors_readable_cached = false;
    g_heading_bridge_live = true;
    g_cl_mgrs[0].has_heading = true;
    g_cl_mgrs[0].latest.magneticHeading = 123.5;
    wc_cl_on_evt(mgr, NULL, NULL);
    assert(orig_evt_calls == 1);
    assert(wc_cl_get(mgr, NULL) == (id)0xcafe && orig_get_calls == 1 && alloc_calls == 1 && last_alloc_heading == 123.5);
    return 0;
}
''')

if __name__=="__main__":
    unittest.main(verbosity=2)
