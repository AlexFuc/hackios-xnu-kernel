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
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror","-Wno-unused-function","-fsanitize=address,undefined",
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
    assert(wc_timed_read(3,&batch,rows,&reopen)==7 && rows[1].count==64 && calls==5);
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
    assert(batch.diag.seq_skip[1]==1 && r.diag.generation_changes==2);
    assert(r.diag.lost[1]==1 && r.diag.raw_backwards[1]==1 && r.diag.raw_missing[1]==1);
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

    def _compass_fixture(self):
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
        return harness

    def test_compass_publication_continuity(self):
        harness=self._compass_fixture()
        for n in range(1,8):
            with self.subTest(scenario=n):
                self.c("#define TEST_ID %d\n"%n+harness)

    def test_core_motion_attitude_matches_published_heading(self):
        # Extract heading from the device's top edge in the published NWU
        # rotation matrix, independently of the scalar CoreMotion heading.
        source = self._compass_fixture().replace("int main(void) {", "int previous_cases(void) {")
        self.c("#define TEST_ID 1\n"+source+r'''
int main(void) {
    setup();
    double h;
    assert(heading(&h));
    for(int i=0;i<4;++i) {
        double m[3];
        rotate_field(m,(i%2 ? -1 : 1)*.21);
        mag_publication_gap(desk,m,160);
        assert(heading(&h));
        struct waffle_cm_device_motion_arg dm;
        struct waffle_cm_device_motion_internal_arg info;
        uint64_t ts;
        assert(wc_fill_dm_locked(&dm,&info,&ts));
        assert(ts==g_fused_ts && diff(dm.heading,h)<.0001);
        struct waffle_cm_quat q=dm.quaternion;
        double north=2*(q.x*q.y-q.w*q.z), west=1-2*(q.x*q.x+q.z*q.z);
        double az=atan2(-west,north)*180/M_PI;
        fprintf(stderr,"CL %.3f DM %.3f quaternion %.3f delta %.3f\n",h,dm.heading,az,diff(h,az));
        assert(diff(h,az)<.0001);
        assert(fabs(2*(q.x*q.z-q.w*q.y)-g_vectors.up[0])<1e-8);
        assert(fabs(2*(q.y*q.z+q.w*q.x)-g_vectors.up[1])<1e-8);
        assert(fabs(1-2*(q.x*q.x+q.y*q.y)-g_vectors.up[2])<1e-8);
        assert(fabs(dm.magneticField.x-m[0])<1e-5);
    }
    return 0;
}
''')

    def test_motion_polling_reads_completed_drain_only(self):
        # Exercise the actual publication and snapshot-copy helpers, not a
        # reference implementation. Verify the production getter/callback
        # callsites are wired to those helpers.
        full=(SRC/"waffle_compass26.c").read_text(encoding="utf8")
        cm=full[full.index("static id\nwc_cm_dm("):full.index("static id\nwc_cm_acc_data(")]
        reader=full[full.index("static void *\nwc_reader_thread("):full.index("static void\nwc_maybe_spawn_reader(")]
        cl=full[full.index("static id\nwc_cl_get("):full.index("/* ---- CoreMotion 9-DoF")]
        self.assertIn("tracked && wc_copy_published_dm_locked(&dm, &dmi, &ts)",cm)
        self.assertNotIn("wc_fill_dm_locked",cm)
        self.assertIn("have_h = wc_publish_motion_locked(&ch)",reader)
        self.assertIn("bool have_dm = wc_copy_published_dm_locked(&dm, &dmi, &dm_ts)",reader)
        self.assertIn("if (!tracked) ok = wc_copy_published_heading_locked(&ch)",cl)
        source=self._compass_fixture().replace("int main(void) {", "int previous_cases(void) {")
        self.c("#define TEST_ID 1\n"+source+r'''
static void poll(unsigned times, uint64_t committed_ts, double committed_h) {
    struct wc_vectors before=g_vectors;
    bool pending=g_heading_pending;
    unsigned i;
    for(i=0;i<times;++i){
        struct waffle_cl_client_heading h;
        struct waffle_cm_device_motion_arg dm;
        struct waffle_cm_device_motion_internal_arg info;
        uint64_t ts=0;
        if(i%2==0){
            assert(wc_copy_published_dm_locked(&dm,&info,&ts));
            assert(wc_copy_published_heading_locked(&h));
        } else {
            assert(wc_copy_published_heading_locked(&h));
            assert(wc_copy_published_dm_locked(&dm,&info,&ts));
        }
        assert(ts==committed_ts);
        assert(diff(dm.heading,committed_h)<.0001 && diff(h.magneticHeading,committed_h)<.0001);
        struct waffle_cm_quat q=dm.quaternion;
        double north=2*(q.x*q.y-q.w*q.z), west=1-2*(q.x*q.x+q.z*q.z);
        assert(diff(atan2(-west,north)*180/M_PI,dm.heading)<.0001);
    }
    assert(!memcmp(&before,&g_vectors,sizeof before));
    assert(g_heading_pending==pending);
}

static void run(unsigned reads, double results[80]) {
    wc_invalidate_motion_locked(7);
    setup();
    struct waffle_cl_client_heading ch;
    struct waffle_cm_device_motion_arg dm;
    struct waffle_cm_device_motion_internal_arg info;
    assert(wc_publish_motion_locked(&ch));
    for(unsigned i=0;i<80;++i){
        uint64_t old_ts=g_motion_publication.fused_ts;
        double old_h=ch.magneticHeading;
        const double w[3]={0,0,.4};
        fake_now+=5000;
        emit(1,w,true,.005);
        assert(g_vectors.travel>0);
        poll(reads,old_ts,old_h);
        emit(0,a,true,.005);
        poll(reads,old_ts,old_h);
        if(i%4==0){
            double m[3]; rotate_field(m,.4*.005*(i+1)+.17);
            emit(2,m,true,.02);
            poll(reads,old_ts,old_h);
        }
        assert(wc_publish_motion_locked(&ch));
        poll(3,g_motion_publication.fused_ts,ch.magneticHeading);
        results[i]=ch.magneticHeading;
    }
    // Callback and several poll-only managers consume the same committed
    // timestamp/value, but a gap, expiry or reset cannot create fresh data.
    fake_now+=300000;
    assert(!wc_copy_published_dm_locked(&dm,&info,NULL));
    assert(!wc_copy_published_heading_locked(&ch));
    wc_invalidate_motion_locked(1);
    assert(!wc_copy_published_dm_locked(&dm,&info,NULL));
    assert(!wc_publish_motion_locked(&ch));
    assert(!wc_copy_published_heading_locked(&ch));
    // Recover on genuine remapping; no stale pre-epoch snapshot is revived.
    fake_now+=10000;
    emit(0,a,true,0);
    emit(1,desk,true,.01);
    emit(2,m0,true,.01);
    assert(!wc_copy_published_dm_locked(&dm,&info,NULL));
    assert(wc_publish_motion_locked(&ch));
    assert(wc_copy_published_dm_locked(&dm,&info,NULL));
    uint64_t committed=g_motion_publication.fused_ts;
    fake_now+=5000;
    emit(1,desk,false,.005);
    assert(!wc_copy_published_dm_locked(&dm,&info,NULL));
    assert(!wc_copy_published_heading_locked(&ch));
    assert(g_motion_publication.fused_ts==committed);
}

int main(void){
    double baseline[80], one[80], many[80];
    run(0,baseline);
    run(1,one);
    run(17,many);
    for(unsigned i=0;i<80;++i){
        assert(diff(baseline[i],one[i])<1e-8);
        assert(diff(baseline[i],many[i])<1e-8);
    }
    assert(diff(baseline[0],baseline[79])>2.0);
    fprintf(stderr,"80 completed drains; 0/1/17 interleaved reads produce identical headings; actual rotation retained\n");
    return 0;
}
''')

    def test_polling_manager_actual_getter(self):
        full=(SRC/"waffle_compass26.c").read_text(encoding="utf8")
        cm=full[full.index("static id\nwc_cm_dm("):full.index("static id\nwc_cm_acc_data(")]
        source=self._compass_fixture().replace("int main(void) {", "int previous_cases(void) {")
        self.c("#define TEST_ID 1\n"+source+r'''
typedef void *id;
typedef void *SEL;
#define nil NULL
#define WC_MAX_MGRS 2
enum { WC_DM_GET, WC_DM_NATIVE_GET };
static bool g_dm_abi_ok=true;
static int g_lock;
static void os_unfair_lock_lock(int *lock){assert(*lock==0); *lock=1;}
static void os_unfair_lock_unlock(int *lock){assert(*lock==1); *lock=0;}
static struct {uintptr_t key;} g_cm_mgrs[WC_MAX_MGRS];
static struct waffle_cm_device_motion_arg returned_dm;
static uint64_t returned_ts;
static unsigned routes[2], native_calls;
static void wc_note_route(unsigned route,id obj){if(obj) ++routes[route];}
static SEL sel_registerName(const char *s){return (SEL)s;}
static id objc_msgSend(id obj,SEL sel){assert(!strcmp((const char *)sel,"autorelease")); return obj;}
static id wc_alloc_dm_obj(const struct waffle_cm_device_motion_arg *dm,
    const struct waffle_cm_device_motion_internal_arg *info,uint64_t ts){
    assert(g_lock==0 && info->headingAccuracy>0);
    returned_dm=*dm; returned_ts=ts; return &returned_dm;
}
static id native_obj(id self,SEL cmd){(void)self;(void)cmd;++native_calls;return (id)0x33;}
static id (*g_orig_cm_dm)(id,SEL)=native_obj;
'''+cm+r'''
int main(void){
    id mgr1=(id)0x11,mgr2=(id)0x22,untracked=(id)0x44;
    g_cm_mgrs[0].key=(uintptr_t)mgr1;g_cm_mgrs[1].key=(uintptr_t)mgr2;
    // Before first full drain, tracked getter retains ordinary fallback.
    assert(wc_cm_dm(mgr1,NULL)==(id)0x33 && native_calls==1);
    setup();
    struct waffle_cl_client_heading ch;
    assert(wc_publish_motion_locked(&ch));
    uint64_t prior=g_motion_publication.fused_ts;
    double angle=ch.magneticHeading;
    const double w[3]={0,0,.4};
    fake_now+=5000;
    emit(1,w,true,.005);
    double travel=g_vectors.travel;
    assert(travel>0);
    for(unsigned i=0;i<10;++i){
        assert(wc_cm_dm(i%2?mgr1:mgr2,NULL)==&returned_dm);
        assert(returned_ts==prior && diff(returned_dm.heading,angle)<.0001);
        assert(g_vectors.travel==travel);
    }
    emit(0,a,true,.005);
    assert(wc_publish_motion_locked(&ch));
    assert(wc_cm_dm(mgr1,NULL)==&returned_dm && returned_ts==fake_now);
    assert(wc_cm_dm(untracked,NULL)==(id)0x33 && native_calls==2);
    wc_invalidate_motion_locked(2);
    assert(wc_cm_dm(mgr2,NULL)==(id)0x33 && native_calls==3);
    assert(routes[WC_DM_GET]==11 && routes[WC_DM_NATIVE_GET]==3);
    return 0;
}
''')

    def test_motion_publication_152s_gapped_poll_stress(self):
        source=self._compass_fixture().replace("int main(void) {", "int previous_cases(void) {")
        self.c("#define TEST_ID 1\n"+source+r'''
#define STEPS 30400
static void try_poll(unsigned n){
    struct wc_vectors before=g_vectors;
    for(unsigned i=0;i<n;++i){
        struct waffle_cl_client_heading h;
        struct waffle_cm_device_motion_arg dm;
        struct waffle_cm_device_motion_internal_arg info;
        uint64_t ts=0;
        bool hc=wc_copy_published_heading_locked(&h);
        bool dc=wc_copy_published_dm_locked(&dm,&info,&ts);
        if(dc){
            assert(hc && ts==g_motion_publication.fused_ts && diff(dm.heading,h.magneticHeading)<.0001);
        }
    }
    assert(!memcmp(&before,&g_vectors,sizeof before));
}
static void stress(unsigned polls,const char *label,double result[STEPS]){
    wc_invalidate_motion_locked(7);
    setup();
    struct waffle_cl_client_heading ch;
    assert(wc_publish_motion_locked(&ch));
    double prev=ch.magneticHeading,unwrapped=prev,lo=prev,hi=prev,maxstep=0;
    unsigned pub=0,suppressed=0,jump=0;
    for(unsigned i=1;i<=STEPS;++i){
        fake_now+=5000;
        bool am=((i+17)%149)>=20, gm=((i+41)%137)>=19, mm=((i+69)%163)>=24;
        double av[3]={-.05+.06*sin(i*.013),.24+.08*cos(i*.029),9.89+.06*sin(i*.047)};
        double gv[3]={.001*sin(i*.04),.002+.001*sin(i*.057),-.003+.001*cos(i*.09)};
        if(i%131==0) gv[2]=-.009;
        double mv[3]={17.6+sin(i*.17),-18.9+cos(i*.11),-34.4+.7*sin(i*.03)};
        emit(0,av,am,.005); try_poll(polls);
        emit(1,gv,gm,.005); try_poll(polls);
        if(i%4==0){emit(2,mv,mm,.02); try_poll(polls);}
        if(!wc_publish_motion_locked(&ch)){++suppressed;result[i-1]=-1;continue;}
        ++pub; result[i-1]=ch.magneticHeading;
        double d=remainder(ch.magneticHeading-prev,360.);
        unwrapped+=d; lo=fmin(lo,unwrapped); hi=fmax(hi,unwrapped);
        maxstep=fmax(maxstep,fabs(d)); if(fabs(d)>=1) ++jump;
        prev=ch.magneticHeading;
    }
    assert(pub>15000 && suppressed>10000 && jump==0 && hi-lo<1.0);
    fprintf(stderr,"%s 152s: pub=%u suppressed=%u span=%.3f maxstep=%.3f jumps=%u\n",
            label,pub,suppressed,hi-lo,maxstep,jump);
}
int main(void){
    static double a[STEPS],b[STEPS];
    stress(0,"no poll",a);
    stress(17,"interleaved polls",b);
    for(unsigned i=0;i<STEPS;++i) assert(a[i]==b[i]);
    return 0;
}
''')

    def test_motion_publication_independent_pose_and_wrap(self):
        source=self._compass_fixture().replace("int main(void) {", "int previous_cases(void) {")
        self.c("#define TEST_ID 1\n"+source+r'''
static void cross3(const double a[3], const double b[3], double c[3]){
    c[0]=a[1]*b[2]-a[2]*b[1]; c[1]=a[2]*b[0]-a[0]*b[2]; c[2]=a[0]*b[1]-a[1]*b[0];
}
static void rotate3(struct waffle_cm_quat q,const double b[3],double result[3]){
    // Independent Hamilton active rotation q*(0,b)*q^-1.
    const double xyz[3]={q.x,q.y,q.z};
    double c[3], d[3]; cross3(xyz,b,c); cross3(xyz,c,d);
    for(unsigned k=0;k<3;++k) result[k]=b[k]+2*(q.w*c[k]+d[k]);
}
static void geom(double pitch,double roll,double theta,bool camera,
                 double up[3],double north[3],double east[3]){
    up[0]=sin(roll); up[1]=sin(pitch)*cos(roll); up[2]=cos(pitch)*cos(roll);
    // Build a horizontal unit vector in the direction of the selected
    // physical edge, not by reversing the implementation's quaternion code.
    const double axis[3]={0,camera?0.:1.,camera?-1.:0.};
    const double d=axis[0]*up[0]+axis[1]*up[1]+axis[2]*up[2];
    double front[3], right[3];
    for(unsigned k=0;k<3;++k) front[k]=(axis[k]-d*up[k])/sqrt(1-d*d);
    cross3(front,up,right);
    for(unsigned k=0;k<3;++k) north[k]=cos(theta)*front[k]-sin(theta)*right[k];
    cross3(north,up,east);
}
static void deliver_pose(const double up[3], const double north[3],
                         const double gyro[3], double dt){
    double acc[3], mag[3];
    for(unsigned k=0;k<3;++k){acc[k]=9.80665*up[k]; mag[k]=42*north[k]-20*up[k];}
    emit(0,acc,true,dt); emit(1,gyro,true,dt); emit(2,mag,true,dt);
}
static void test_pose(double pitch,double roll,double degrees,bool camera) {
    wc_invalidate_motion_locked(7);
    fake_now+=1000000;
    const double w[3]={0,0,0};
    double up[3], north[3], east[3];
    geom(pitch*M_PI/180.,roll*M_PI/180.,degrees*M_PI/180.,camera,up,north,east);
    deliver_pose(up,north,w,0);
    struct waffle_cl_client_heading heading;
    struct waffle_cm_device_motion_arg dm;
    struct waffle_cm_device_motion_internal_arg info;
    uint64_t ts;
    assert(wc_publish_motion_locked(&heading));
    assert(wc_copy_published_dm_locked(&dm,&info,&ts) && ts==fake_now);
    assert(diff(heading.magneticHeading,degrees)<.0001);
    assert(diff(dm.heading,degrees)<.0001);
    // Actual world coordinates of known physical North/East/Up vectors.
    // NWU convention means that East maps to negative second axis.
    const double *v[3]={north,east,up};
    const double expect[3][3]={{1,0,0},{0,-1,0},{0,0,1}};
    struct waffle_cm_quat q=dm.quaternion, neg={.w=-q.w,.x=-q.x,.y=-q.y,.z=-q.z};
    for(unsigned i=0;i<3;++i){
        double actual[3], neg_actual[3];
        rotate3(q,v[i],actual); rotate3(neg,v[i],neg_actual);
        for(unsigned k=0;k<3;++k){
            assert(fabs(actual[k]-expect[i][k])<1e-8);
            assert(fabs(neg_actual[k]-actual[k])<1e-8);
        }
    }
}

int main(void){
    const double angles[]={0.,90.,179.9,180.,270.,359.9};
    for(unsigned i=0;i<sizeof angles/sizeof angles[0];++i){
        test_pose(0.,0.,angles[i],false);
        test_pose(30.,-23.,angles[i],false);
        test_pose(80.,15.,angles[i],true);
    }
    // Continuous true turn across 359->0, not a per-epoch reset test.
    wc_invalidate_motion_locked(7);
    fake_now+=1000000;
    double degree=359., last=degree;
    double up[3],north[3],east[3];
    const double still[3]={0,0,0}, turn[3]={0,0,-.1};
    geom(0,0,degree*M_PI/180.,false,up,north,east);
    deliver_pose(up,north,still,0);
    struct waffle_cl_client_heading heading;
    assert(wc_publish_motion_locked(&heading));
    bool wrapped=false;
    for(unsigned i=1;i<=120;++i){
        fake_now+=5000;
        degree+=.005*.1*180/M_PI;
        geom(0,0,degree*M_PI/180.,false,up,north,east);
        deliver_pose(up,north,turn,.005);
        assert(wc_publish_motion_locked(&heading));
        double h=heading.magneticHeading;
        assert(h>=0 && h<360 && diff(last,h)<.1);
        if(last>359 && h<1) wrapped=true;
        last=h;
    }
    assert(wrapped && diff(last,degree)<.2);
    fprintf(stderr,"18 known pose/azimuth combinations incl. upright and combined tilt; q/-q world-vector projections and live 359->0 turn pass\n");
    return 0;
}
''')

    def test_kernel_reader_pause_recovery(self):
        """Exercise the actual SSC drain, shared production reader, and compass consumer.

        A synthetic scheduling pause is not an exact replay. At 200 Hz, loss
        in 64-sample accel/gyro history but not 50 Hz mag history matches the
        observed *pattern* of independently reset fast streams.
        """
        import re
        kernel=(SRC.parents[3]/"xnu/files/bsd/dev/annibale/annibale_sensors_ssc.inc").read_text(encoding="utf8")
        capacity=int(re.search(r"#define SSC_MOTION_HISTORY (\d+)u",kernel)[1])
        drain=kernel[kernel.index("static uint32_t\nssc_motion_distance("):kernel.index("static int\nssc_drain_motion(")]
        common=self._compass_fixture().replace("int main(void) {","int original_compass_fixture(void) {",1)
        pre=r'''
#include <sys/ioctl.h>
static int fake_fifo_ioctl(int,unsigned long,void *);
#define ioctl fake_fifo_ioctl
'''
        simulator=r'''
#define ANNIBALE_MOTION_SENSOR_ACCEL 0
#define ANNIBALE_MOTION_SENSOR_GYRO 1
#define ANNIBALE_MOTION_SENSOR_MAG 2
#define ANNIBALE_MOTION_DRAIN_MAX 32
#define SSC_MOTION_HISTORY CAPACITY
typedef struct waffle_motion_snapshot_v1 annibale_motion_snapshot_v1;
#define annibale_motion_record_v2 wc_timed_sample
struct ssc_motion_stream {
    struct { bool valid; } suid;
    annibale_motion_snapshot_v1 sample;
    uint32_t head,used;
    struct wc_timed_sample history[SSC_MOTION_HISTORY];
};
static struct ssc_motion_stream ssc_accel,ssc_gyro,ssc_mag;
static bool waffle=true,ssc_srv_up=true;
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
'''+drain+r'''
static struct ssc_motion_stream *streams[3]={&ssc_accel,&ssc_gyro,&ssc_mag};
static unsigned dropped_total[3],last_pages[3];
static int fake_fifo_ioctl(int fd,unsigned long op,void *arg) {
    (void)fd; int rc;
    if(op==ANNIBALE_SENSORS_DRAIN_MOTION_V2) {
        struct wc_timed_drain *d=arg;
        rc=ssc_drain_motion_common(d->sensor,d->since_sequence,&d->count,&d->dropped,NULL,d->samples);
        dropped_total[d->sensor]+=d->dropped; ++last_pages[d->sensor];
        return rc;
    }
    assert(op==ANNIBALE_SENSORS_DRAIN_MOTION_V1);
    struct wc_drain *d=arg;
    rc=ssc_drain_motion_common(d->sensor,d->since_sequence,&d->count,&d->dropped,d->samples,NULL);
    dropped_total[d->sensor]+=d->dropped; ++last_pages[d->sensor];
    return rc;
}
static uint64_t rawtime(uint64_t ap) { return ap*192/10; }
static void push(unsigned k,const double v[3],bool mapped) {
    struct ssc_motion_stream *st=streams[k]; st->suid.valid=true;
    st->sample.received_at=mapped?fake_now:0;
    if(!++st->sample.sequence) ++st->sample.sequence;
    for(unsigned j=0;j<3;j++) st->sample.sensor_xyz_milli[j]=(int32_t)lround(v[j]*1000);
    st->history[st->head]=(struct wc_timed_sample){
        .sample=st->sample,.ssc_ticks=rawtime(fake_now),
        .ap_received_at=fake_now+1000,.generation=1,
        .flags=WC_RAW_TIME|(mapped?WC_AP_TIME:0)
    };
    st->head=(st->head+1u)%SSC_MOTION_HISTORY;
    if(st->used<SSC_MOTION_HISTORY) ++st->used;
}
static void seed_reader(struct wc_timed_reader *rd) {
    rd->mode=WC_V2;rd->generation=1;
    for(unsigned k=0;k<3;k++) {
        streams[k]->suid.valid=true; streams[k]->sample.sequence=1000;
        rd->cursor[k]=1000; rd->raw_seen[k]=rawtime(fake_now); rd->ap_seen[k]=fake_now;
    }
}
static unsigned consume_batch(struct wc_timed_reader *rd) {
    struct wc_timed_window windows[3]; unsigned idx[3]={0}; bool reopen;
    unsigned reset=wc_timed_read(3,rd,windows,&reopen), observed_reset=reset;
    assert(!reopen);
    if(reset) wc_invalidate_motion_locked(reset);
    struct wc_timed_event e;int k;
    while((k=wc_timed_next(rd,windows,idx,1,1,&e))>=0) {
        if(e.discontinuity && !(reset&(1u<<k))) {
            observed_reset|=1u<<k;
            wc_invalidate_motion_locked(1u<<k);
        }
        reset&=~(1u<<k);
        double xyz[3];
        for(unsigned j=0;j<3;j++) xyz[j]=e.sample.sensor_xyz_milli[j]*.001;
        wc_consume_motion_locked((unsigned)k,&e,xyz,wc_ticks_to_sec(e.sample.received_at));
    }
    return observed_reset;
}
int main(void) {
    setup();
    double before=0., after=0.;
    assert(heading(&before));
    struct wc_timed_reader rd={0};seed_reader(&rd);
    // A 600 ms userland scheduling pause while the actual SSC ring keeps
    // accepting 200 Hz gyro/accel and 50 Hz mag observations.
    for(unsigned i=1;i<=120;i++) {
        fake_now+=5000;
        push(0,a,i%7!=0);
        push(1,desk,i%7!=1);
        if(i%4==0) push(2,noisy,i%20!=0);
    }
    unsigned reset=consume_batch(&rd);
    // The final pause samples may lack AP mapping: genuinely resume all
    // three streams before examining a published absolute heading.
    for(unsigned i=1;i<=4;i++) {
        fake_now+=5000;push(0,a,true);push(1,desk,true);
        if(i==4) push(2,noisy,true);
    }
    reset|=consume_batch(&rd);
    bool ok=heading(&after);
    fprintf(stderr,"FIFO capacity=%u pause=600ms drops=%u/%u/%u reset=%u heading=%d %.3f -> %.3f delta=%.3f pages=%u/%u/%u\n",
        SSC_MOTION_HISTORY,dropped_total[0],dropped_total[1],dropped_total[2],reset,
        ok,before,after,diff(before,after),last_pages[0],last_pages[1],last_pages[2]);
    assert(ok);
    assert(reset==0 && !dropped_total[0] && !dropped_total[1] && !dropped_total[2]);
    assert(diff(before,after)<1.);
    assert(rd.cursor[0]==1124 && rd.cursor[1]==1124 && rd.cursor[2]==1031);
    assert(rd.diag.lost[0]==0 && rd.diag.lost[1]==0 && rd.diag.lost[2]==0);
    assert(rd.diag.max_window[0]==120 && rd.diag.max_window[1]==120);
    assert(rd.diag.ap_unmapped[0]>0 && rd.diag.ap_unmapped[1]>0 && rd.diag.ap_unmapped[2]>0);
    // A 1.5s scheduling gap exceeds even the new finite history. Genuine
    // information loss stays an explicit reset; a real rotation cannot be frozen.
    before=after;
    double moving[3]={0,0,M_PI/3};
    double rotated[3];
    for(unsigned i=1;i<=300;i++) {
        fake_now+=5000;
        push(0,a,true);push(1,moving,true);
        if(i%4==0) {
            rotate_field(rotated,moving[2]*i*.005);
            push(2,rotated,true);
        }
    }
    reset=consume_batch(&rd);
    for(unsigned i=1;i<=4;i++) {
        fake_now+=5000;push(0,a,true);push(1,desk,true);
        if(i==4) push(2,rotated,true);
    }
    reset|=consume_batch(&rd);
    assert(heading(&after));
    fprintf(stderr,"FIFO hard loss 1.5s drops=%u/%u/%u reset=%u heading %.3f -> %.3f delta=%.3f full=%llu/%llu/%llu defer=%llu\n",
        dropped_total[0],dropped_total[1],dropped_total[2],reset,before,after,diff(before,after),
        (unsigned long long)rd.diag.full[0],(unsigned long long)rd.diag.full[1],
        (unsigned long long)rd.diag.full[2],(unsigned long long)rd.diag.deferred);
    assert((reset&3u)==3u && !(reset&4u));
    assert(dropped_total[0]==44 && dropped_total[1]==44 && dropped_total[2]==0);
    assert(rd.diag.lost[0]==44 && rd.diag.lost[1]==44 && rd.diag.lost[2]==0);
    assert(diff(before,after)>45.);
    assert(rd.cursor[0]==1428 && rd.cursor[1]==1428 && rd.cursor[2]==1107);
    return 0;
}
'''
        self.c("#define TEST_ID 1\n#define CAPACITY %d\n"%capacity+pre+common+simulator)

    def test_full_window_defers_unknown_stream_tail(self):
        self.c(r'''
#include <assert.h>
#include "waffle_motion_fifo.h"
static struct wc_timed_sample rec(uint32_t seq,uint64_t ap,uint64_t raw) {
    return (struct wc_timed_sample){.sample={.sequence=seq,.received_at=ap},
        .ssc_ticks=raw,.ap_received_at=ap+1000,.generation=1,.flags=WC_RAW_TIME|WC_AP_TIME};
}
int main(void) {
    struct wc_timed_reader r={.mode=WC_V2,.generation=1};
    struct wc_timed_window rows[3]={0};
    unsigned ix[3]={0};
    struct wc_timed_event e;
    rows[1].count=WC_HISTORY_LIMIT;
    for(unsigned i=0;i<WC_HISTORY_LIMIT;i++)
        rows[1].samples[i]=rec(i+1,(i+1)*100000ULL,(i+1)*96000ULL);
    const uint64_t tail=WC_HISTORY_LIMIT*100000ULL;
    rows[2].count=2;
    rows[2].samples[0]=rec(1,tail-10000,WC_HISTORY_LIMIT*96000ULL-9600);
    rows[2].samples[1]=rec(2,tail+20000,WC_HISTORY_LIMIT*96000ULL+19200);
    int k; unsigned seen=0;
    while((k=wc_timed_next(&r,rows,ix,1,1,&e))>=0) {
        assert(!(k==2 && e.sample.sequence==2));
        ++seen;
    }
    assert(seen==WC_HISTORY_LIMIT+1 && ix[2]==1 && r.cursor[2]==1);
    assert(r.diag.deferred==1 && r.cursor[1]==WC_HISTORY_LIMIT);
    /* Next poll can fetch the unknown fast tail before the deferred mag. */
    memset(rows,0,sizeof(rows));memset(ix,0,sizeof(ix));
    rows[1].count=1;rows[1].samples[0]=rec(WC_HISTORY_LIMIT+1,tail+10000,WC_HISTORY_LIMIT*96000ULL+96000);
    rows[2].count=1;rows[2].samples[0]=rec(2,tail+20000,WC_HISTORY_LIMIT*96000ULL+19200);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==1 && !e.discontinuity && e.sample.sequence==WC_HISTORY_LIMIT+1);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==2 && !e.discontinuity && e.sample.sequence==2);
    assert(wc_timed_next(&r,rows,ix,1,1,&e)==-1 && r.cursor[2]==2);
    /* Old S/12 users retain the same cursor contract when a window is full. */
    struct wc_window legacy[3]={0};
    memset(ix,0,sizeof(ix));
    uint32_t cursor[3]={0};uint64_t seen_ap[3]={0};
    legacy[1].count=WC_HISTORY_LIMIT;
    for(unsigned i=0;i<WC_HISTORY_LIMIT;i++)
        legacy[1].samples[i]=(struct waffle_motion_snapshot_v1){.sequence=i+1,.received_at=(i+1)*100000ULL};
    legacy[2].count=2;
    legacy[2].samples[0]=(struct waffle_motion_snapshot_v1){.sequence=1,.received_at=tail-10000};
    legacy[2].samples[1]=(struct waffle_motion_snapshot_v1){.sequence=2,.received_at=tail+20000};
    const struct waffle_motion_snapshot_v1 *sample;
    while(wc_next_sample(legacy,ix,cursor,seen_ap,&sample)>=0) {}
    assert(ix[2]==1 && cursor[2]==1 && cursor[1]==WC_HISTORY_LIMIT);
    return 0;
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
enum { WC_CL_GET, WC_CL_NATIVE };
static unsigned routes[2], reads;
static void wc_note_route(unsigned route,id data) { if(data) routes[route]++; }
static bool wc_copy_published_heading_locked(struct waffle_cl_client_heading *ch) {
    ++reads;
    if (reads==1) return false;
    ch->magneticHeading=89.;
    return true;
}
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
    assert(reads==1 && routes[WC_CL_GET]==1 && routes[WC_CL_NATIVE]==1);
    return 0;
}
''')

if __name__=="__main__":
    unittest.main(verbosity=2)
