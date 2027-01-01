"""Exercise the actual generic Wi-Fi clock publisher, no device or network.

The lvalue boundary fixture deterministically inserts another ordinary clock
publication between an older read/compare and its attempted store. It does not
execute firmware, timers or radio callbacks.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[2] / "wifi/lx/src/lx_timer.inc"
MODEL = r"""
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

static unsigned long slot;
static unsigned long now_ms;
static unsigned calls;
static bool interleave;
static unsigned long competing;
static unsigned long *clock_slot(void) {
    if (++calls==2 && interleave) {
        /* A later observer completes its publication first. */
        slot=competing;
    }
    return &slot;
}
#define jiffies (*clock_slot())
static uint64_t lx_os_nanoseconds(void) { return (uint64_t)now_ms*1000000ull; }
"""
CASES = r"""
static void step(unsigned long old, unsigned long sample, bool race,
                 unsigned long other, unsigned long expected) {
    slot=old; now_ms=sample; interleave=race; competing=other; calls=0;
    lx_clock_read();
    assert(slot==expected);
}
int main(void) {
    step(100,150,false,0,150);
    step(150,150,false,0,150);
    step(150,149,false,0,150);
    /* Stale caller must not revert the most recent publication. */
    step(100,150,true,200,200);
    /* A CAS retry may still advance when the intervening value is lower. */
    step(100,150,true,120,150);
    /* Preserve existing wrap-around ordering. */
    step(ULONG_MAX-2,1,false,0,1);
    step(ULONG_MAX-2,1,true,2,2);
    return 0;
}
"""


TICKER_STUBS = r"""
#include <setjmp.h>
#define nitems(x) (sizeof(x)/sizeof((x)[0]))
#define WORK_DELAYED 4
#define atomic_set(p,v) (*(p)=(v))
struct workqueue_struct { int unused; };
struct work_struct { struct workqueue_struct *work_queue; unsigned state; };
struct delayed_work { struct work_struct work; };
struct timer_list { unsigned long expires; void (*function_415)(struct timer_list *); };
static struct timer_list *armed[16];
static struct timer_list *firing;
static void *ticker_thread;
static struct { struct delayed_work *work; unsigned long when; } later[16];
static bool queue_room;
static unsigned queues, timer_calls, lock_held, sleeps;
static unsigned long long first_sleep;
static jmp_buf pause_ticker;
static int lx_radio_state_mode(void) { return 0; }
static void *lx_os_thread_self(void) { return (void *)1; }
static void lx_os_lock(void) { assert(lock_held==0); lock_held=1; }
static void lx_os_unlock(void) { assert(lock_held==1); lock_held=0; }
static void lx_os_wakeup(void *event) { (void)event; }
static void lx_os_sleep(void *event,unsigned long long ns) {
    assert(lock_held==1 && event==&jiffies);
    if (++sleeps==2) { lock_held=0; longjmp(pause_ticker,1); }
    first_sleep=ns;
    assert(ns%1000000ull==0u);
    now_ms+=(unsigned long)(ns/1000000ull);
}
static bool work_queue_locked(struct workqueue_struct *q,struct work_struct *w) {
    assert(lock_held==1 && q && w); queues++; return queue_room;
}
static bool work_can_queue_locked(struct workqueue_struct *q,struct work_struct *w) {
    assert(lock_held==1 && q && w);return true;
}
static bool linux_queue_work_on(int c,struct workqueue_struct *q,struct work_struct *w) {
    (void)c;(void)q;(void)w;return false;
}
"""
TICKER_CASES = r"""
static void generic_timer(struct timer_list *t) { assert(!lock_held && t);timer_calls++; }
int main(void) {
    struct workqueue_struct q={0};
    struct delayed_work work={0};
    struct timer_list timer={.expires=101,.function_415=generic_timer};
    now_ms=100;
    assert(linux_queue_delayed_work_on(0,&q,&work,1));
    assert(later[0].when==101 && work.work.state==WORK_DELAYED);
    armed[0]=&timer; queue_room=false;
    if (!setjmp(pause_ticker)) ticker(NULL);
    assert(first_sleep==1000000ull && timer_calls==1 && !armed[0]);
    assert(queues==1 && later[0].work==&work && later[0].when==102);
    sleeps=0; queue_room=true;
    if (!setjmp(pause_ticker)) ticker(NULL);
    assert(first_sleep==1000000ull && queues==2 && later[0].work==NULL);
    assert(slot==102 && timer_calls==1);
    return 0;
}
"""

class WiFiClockTest(unittest.TestCase):
    def test_deterministic_clock_publication_interleave(self):
        source=SRC.read_text(encoding="utf-8")
        start=source.index("void\nlx_clock_read(void)")
        end=source.index("\nuint64_t lkpi_msec2hz_rem",start)
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/"clock-fixture"
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror",
                            "-fsanitize=address,undefined","-fno-pie","-no-pie",
                            "-x","c","-","-o",str(exe)],
                           input=MODEL+source[start:end]+CASES,text=True,check=True)
            p=subprocess.run([str(exe)],capture_output=True,text=True)
            self.assertEqual(p.returncode,0,p.stderr)


    def test_generic_ticker_snapshot_and_delayed_queue_retry(self):
        s=SRC.read_text(encoding="utf-8")
        clock=s[s.index("void\nlx_clock_read(void)"):s.index("\nuint64_t lkpi_msec2hz_rem")]
        timer=s[s.index("static void\nticker("):s.index("\n/* Work that is to be queued")]
        delayed=s[s.index("bool\nlinux_queue_delayed_work_on("):s.index("\nstatic bool\nwork_cancel_timer_locked")]
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/"timer-fixture"
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror","-Wno-unused-parameter",
                            "-fsanitize=address,undefined","-fno-pie","-no-pie",
                            "-x","c","-","-o",str(exe)],
                           input=MODEL+"#include <stdio.h>\n"+clock+TICKER_STUBS+timer+delayed+TICKER_CASES,
                           text=True,check=True)
            subprocess.run([str(exe)],check=True)

if __name__ == "__main__":
    unittest.main(verbosity=2)
