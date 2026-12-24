"""Exercise the shared production FIFO transport and Metal dirty set without Apple frameworks."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
SRC = ROOT / 'tools/waffle/userland/src'


class MotionTests(unittest.TestCase):
    def run_c(self, body):
        cc = shutil.which('cc')
        self.assertTrue(cc, 'host C compiler required')
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ('motion.exe' if os.name == 'nt' else 'motion')
            subprocess.run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(SRC),
                            '-x', 'c', '-', '-o', str(exe)], input=body, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    def test_ioctl_and_delivery_order(self):
        self.run_c(r'''#include <assert.h>
#include <stdio.h>
#include <sys/ioctl.h>
static int fake_io(int, unsigned long, void *);
#define ioctl fake_io
#include "waffle_motion_fifo.h"
static int mode, calls;
static int fake_io(int fd, unsigned long op, void *arg) {
    (void)fd; calls++;
    if (op == ANNIBALE_SENSORS_DRAIN_MOTION_V1) {
        struct wc_drain *d = arg;
        if (mode == 1 || mode == 2) { errno = mode == 1 ? EAGAIN : ENOTTY; return -1; }
        if (mode == 3) { d->count = 33; return 0; }
        if (mode == 4) {
            unsigned start = d->since_sequence - 100;
            unsigned total = d->sensor != 2 ? 58 : 12;
            assert(start<=total);
            d->count = total-start < 32 ? total-start : 32;
            for(unsigned j=0;j<d->count;++j){
                d->samples[j].sequence = 101+start+j;
                d->samples[j].received_at = 1000+(d->sensor==2?50:10)*(start+j)+d->sensor;
            }
            return 0;
        }
        assert(d->sensor <= 2 && d->since_sequence == 71);
        d->count = 3;
        for (unsigned j=0; j<3; ++j) {
            d->samples[j].sequence = 72+j;
            d->samples[j].received_at = 500 + 10*j + d->sensor;
        }
        return 0;
    }
    assert(op == ANNIBALE_SENSORS_GET_GYRO_V1);
    struct waffle_motion_snapshot_v1 *s = arg;
    s->received_at = 500; s->sequence = 1;
    return 0;
}
int main(void) {
    struct wc_window rows[3]; bool legacy=false;
    unsigned ix[3]={0}; uint32_t curs[3]={71,71,71}; uint64_t seen[3]={0};
    for (unsigned k=0;k<3;k++) assert(!wc_read_window(3,k,curs[k],&legacy,rows+k));
    rows[0].samples[1].received_at = 500; /* duplicate time must still advance cursor */
    const struct waffle_motion_snapshot_v1 *s;
    int k, n=0; uint64_t t=0;
    while ((k=wc_next_sample(rows,ix,curs,seen,&s))>=0) {
        assert(s->received_at > t && seen[k]==s->received_at); t=s->received_at; ++n;
    }
    assert(n==8 && t==522 && curs[0]==74 && curs[1]==74 && curs[2]==74);
    mode=4; calls=0; n=0; t=0;
    for(unsigned i=0;i<3;++i){
        curs[i]=100; ix[i]=0; seen[i]=0;
        assert(!wc_read_window(3,i,curs[i],&legacy,rows+i));
    }
    assert(calls==5 && rows[0].count==58 && rows[1].count==58 && rows[2].count==12);
    while(wc_next_sample(rows,ix,curs,seen,&s)>=0) {
        assert(s->received_at > t); t=s->received_at; ++n;
    }
    assert(n==128 && t==1571);
    mode=1; calls=0; assert(wc_read_window(3,1,0,&legacy,rows)<0 && !legacy && calls==1 && !rows->count);
    mode=3; assert(!wc_read_window(3,1,0,&legacy,rows) && !rows->count);
    mode=2; calls=0; assert(!wc_read_window(3,1,0,&legacy,rows) && legacy && calls==2 && rows->count==1);
    calls=0; assert(!wc_read_window(3,1,1,&legacy,rows) && calls==1 && rows->count==0);
}
''')

    def test_service_poll_and_cadence(self):
        # Run the actual input26 timer entry point, with only the device and HID outputs replaced.
        source = (SRC / 'waffle_accel.c').read_text(encoding='utf8')
        poll = source[source.index('static void\npoll_motion('):source.index('void\nwaffle_accel_start(')]
        gate = source[source.index('struct waffle_gate {'):source.index('static bool\nhid_due(')]
        pre = r'''#include <stdint.h>
#include <assert.h>
#include <sys/ioctl.h>
static int fake_io(int, unsigned long, void *);
#define ioctl fake_io
#include "waffle_motion_fifo.h"
#define O_RDONLY 0
#define O_NONBLOCK 0
#define ANNIBALE_SENSORS_DEVICE "sensors"
#define open(path, flags) 3
#define close(fd) ((void)(fd))
#define pthread_mutex_lock(x) ((void)(x))
#define pthread_mutex_unlock(x) ((void)(x))
static int round_n;
static struct { unsigned long long last_ts_abs; } g_fusion6;
static struct { unsigned numer, denom; } g_timebase = {1,1};
static void motion_invalidate(unsigned mask) { if (mask & 2) g_fusion6.last_ts_abs=0; }
typedef void *IOHIDEventSystemClientRef;
static uint64_t consumed;
static int emitted[3];
static void push(int kind,const struct wc_timed_event *s) {
    assert(s->ap_valid && s->sample.received_at>consumed); consumed=s->sample.received_at; ++emitted[kind];
}
#define publish_accel(c,s) ((void)(c),push(0,s))
#define publish_gyro(c,s) ((void)(c),push(1,s))
#define publish_mag(c,s) ((void)(c),push(2,s))
static int fake_io(int fd,unsigned long op,void *arg) {
    (void)fd; if (op==ANNIBALE_SENSORS_DRAIN_MOTION_V2) { errno=ENOTTY; return -1; }
    assert(op==ANNIBALE_SENSORS_DRAIN_MOTION_V1);
    struct wc_drain *d=arg; unsigned k=d->sensor;
    if (round_n==2) { errno=EAGAIN; return -1; }
    if (round_n==3) { d->dropped=(k==1); return 0; }
    unsigned n=k==2?1:3;
    assert(d->since_sequence==(round_n?n:0));
    d->count=n;
    for(unsigned j=0;j<n;++j) {
        d->samples[j].received_at=250+round_n*100+j*10+k;
        d->samples[j].sequence=d->since_sequence+j+1;
    }
    return 0;
}
'''
        self.run_c(pre + gate + poll + r'''
int main(void) {
    for (round_n=0;round_n<3;++round_n) poll_motion(NULL);
    assert(emitted[0]==6 && emitted[1]==6 && emitted[2]==2 && consumed==371);
    g_fusion6.last_ts_abs=22;
    poll_motion(NULL); assert(!g_fusion6.last_ts_abs);
    struct waffle_gate g={0}; int n=0;
    for(uint64_t t=5000;t<=1000000;t+=5000) n+=waffle_gate_due(&g,t,16667);
    assert(n==60);
    assert(waffle_gate_due(&g,1005000,5000));
    assert(!waffle_gate_due(&g,1005001,5000));
    assert(waffle_gate_due(&g,9000000,5000)); /* no catch-up burst */
}
''')

    def test_gpu_dirty_set(self):
        src = (ROOT / 'tools/userland-driver/annibalemetal_blit.inc').read_text(encoding='utf8')
        impl = src[src.index('static inline unsigned\nrw_buf_hash_slot'):src.index('static void\nrw_buf_mark_gpu_dirty')]
        self.run_c('#include <stdint.h>\n#include <stdbool.h>\n#include <assert.h>\n' + impl + r'''
int main(void) {
    uintptr_t set[8]={0}, keys[7]; unsigned n=0; bool of=false;
    unsigned found=0; for(uintptr_t i=16;found<7;i+=16)
        if(rw_buf_hash_slot(i,7)==7) keys[found++]=i;
    for(unsigned j=0;j<6;j++) rw_buf_set_insert(set,&n,&of,8,6,keys[j]);
    rw_buf_set_insert(set,&n,&of,8,6,keys[0]);
    assert(n==6 && !of && !rw_buf_set_contains(set,n,of,8,keys[6]));
    for(unsigned j=0;j<6;j++) assert(rw_buf_set_contains(set,n,of,8,keys[j]));
    rw_buf_set_insert(set,&n,&of,8,6,keys[6]);
    assert(of && rw_buf_set_contains(set,n,of,8,0xdead));
}
''')

if __name__ == '__main__':
    unittest.main()
