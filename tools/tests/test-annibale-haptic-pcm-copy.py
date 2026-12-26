"""Ordinary PCM copy error fixture. No hardware, output wave, or device access.

Extract only the long regular sample-write loop and its trailing byte handling.
Short control commands, motor control and all device protection are excluded.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC=Path(__file__).resolve().parents[2]/"xnu/files/bsd/dev/annibale/annibale_haptic.c"
MODEL=r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
typedef long user_ssize_t;
typedef char *caddr_t;
typedef void *event_t;
struct uio { user_ssize_t remain; bool fail_tail, fail_bulk; unsigned copies, tail_calls; };
static unsigned frames, written_frames, wakes, stream_lock, stream;
static uint64_t wrote_us, rest_until_us;
static user_ssize_t uio_resid(struct uio *u) {return u->remain;}
static int uiomove(void *dst,int n,struct uio *u) {
    assert(n>0 && n<=u->remain);
    u->copies++;
    if (n==1) {
        u->tail_calls++;
        if (u->fail_tail) return EFAULT;
    }
    memset(dst,0,(size_t)n);
    u->remain-=n;
    if (n>1 && u->fail_bulk) return EFAULT;
    return 0;
}
static uint64_t now_us(void) { return 100; }
static void lck_spin_lock(unsigned *l) { assert(l==&stream_lock && !*l);*l=1; }
static void lck_spin_unlock(unsigned *l) { assert(l==&stream_lock && *l);*l=0; }
static void stream_push_pcm(unsigned *s,const int16_t *pcm,uint32_t count) {
    assert(s==&stream && stream_lock && pcm); frames+=count;
}
static void thread_wakeup(event_t e) { assert(e==&stream);wakes++; }
static int ordinary_copy(struct uio *uio) {
    int16_t samples[256];
    int error=0;
"""
CASES=r"""
static void reset(void){ frames=written_frames=wakes=stream_lock=0;rest_until_us=0; }
int main(int argc,char **argv) {
    assert(argc==2);
    reset();
    struct uio u={.remain=15};
    if (strcmp(argv[1],"aligned")==0) {
        u.remain=14;
        assert(ordinary_copy(&u)==0 && u.remain==0 && u.tail_calls==0);
        assert(frames==7 && written_frames==7 && wakes==1 && !stream_lock);
    } else if (strcmp(argv[1],"odd-success")==0) {
        assert(ordinary_copy(&u)==0 && u.remain==0 && u.tail_calls==1);
        assert(frames==7 && written_frames==7 && wakes==1 && !stream_lock);
    } else if (strcmp(argv[1],"tail-error")==0) {
        u.fail_tail=true;
        assert(ordinary_copy(&u)==EFAULT && u.remain==1 && u.tail_calls==1);
        assert(frames==7 && written_frames==7 && wakes==1 && !stream_lock);
    } else {
        u.fail_bulk=true;
        assert(ordinary_copy(&u)==EFAULT && u.remain==1 && u.tail_calls==0);
        assert(frames==0 && written_frames==0 && wakes==1 && !stream_lock);
    }
    return 0;
}
"""
class OrdinaryPCM(unittest.TestCase):
    def test_sample_copy_completion(self):
        s=SRC.read_text(encoding="utf-8")
        top=s.index("haptic_write(")
        start=s.index("\twhile (uio_resid(uio) >= 2) {",top)
        end=s.index("\n}\n",start)+3
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/"pcm-copy"
            subprocess.run(["cc","-std=gnu11","-Wall","-Wextra","-Werror",
                            "-fsanitize=address,undefined","-fno-pie","-no-pie",
                            "-x","c","-","-o",str(exe)],
                           input=MODEL+s[start:end]+CASES,text=True,check=True)
            for mode in ("aligned","odd-success","tail-error","bulk-error"):
                with self.subTest(mode=mode):
                    p=subprocess.run([str(exe),mode],capture_output=True,text=True)
                    self.assertEqual(p.returncode,0,p.stderr)
if __name__=="__main__":
    unittest.main(verbosity=2)
