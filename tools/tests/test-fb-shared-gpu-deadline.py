#!/usr/bin/env python3
"""Replay exact Waffle presenter admission and GPU wait methods with simulated IRQ clock."""
import importlib.util
from pathlib import Path
import tempfile

root=Path(__file__).resolve().parents[2]
K=root/"xnu/files/iokit/Kernel"
spec=importlib.util.spec_from_file_location("gpu_fixture",Path(__file__).with_name("test-annibale-gpu-lifetime.py"))
g=importlib.util.module_from_spec(spec);spec.loader.exec_module(g)
src=g.SOURCE.read_text().replace('#include "AnnibaleGPUWait.inc"',g.WAIT.read_text()).replace('#include "AnnibaleGPUSubmit.inc"',g.SUBMIT.read_text())
h=g.unit(src,g.MEMORY.read_text())
pause="static void annibale_gpu_pause(uint32_t, uint32_t poll_us, uint32_t) { delay_for_interval(poll_us, NSEC_PER_USEC); }"
assert pause in h
h=h.replace(pause,'''static bool mock_irq_sleep;
static unsigned pause_calls;
static uint64_t pause_max_end;
static void annibale_gpu_pause(uint32_t, uint32_t poll_us, uint32_t irq_us) {
    assert(poll_us && irq_us >= poll_us);
    pause_calls++;
    delay_for_interval(mock_irq_sleep?irq_us:poll_us,NSEC_PER_USEC);
    pause_max_end=now;
}''')
driver=(K/"MiniIOMobileFramebuffer.cpp").read_text()
pacing=(K/"MiniFramebufferPacing.inc").read_text()
show=g.function(driver,"IOMobileFramebuffer::show")
begin=show.index("\tbool gpu_up = true;")
end=show.index("\tfStatWaiting +=")
prefix=r'''
#define SWAP_GPU_MS 500
#define SWAP_LAYERS 4
#define SWAP_ID 0x50
#define SWAP_SURFACE(l) (0x54+4*(l))
static uint32_t swapWord(const uint8_t *p,unsigned off) { uint32_t w;memcpy(&w,p+off,4);return w; }
static bool planarValid=true;
struct fb_yuv420_plane_view {};
static bool fbIsBiplanarYuv8(uint32_t,uint32_t planes){return planes==2;}
static bool fbValidateYuv420Surface(MiniIOSurface *,fb_yuv420_plane_view *){return planarValid;}
static struct {bool pending;} flip;
static unsigned watchdogs;
static uint64_t flip_look_again(){return now+40*NSEC_PER_MSEC;}
static void flipWatchdog(){watchdogs++;}
class IOMobileFramebuffer {
public:
    bool fGPUStopSaid=false;
    IOLock swapLock{};
    IOLock *fSwapLock=&swapLock;
    unsigned presented=0,dropped=0,finished=0,frameInfo=0;
    bool waitDrawn(MiniIOSurface *);
    bool waitDrawnUntil(MiniIOSurface *,uint64_t);
    bool waitSwapDrawn(const uint8_t *,MiniIOSurface **,uint64_t,bool *);
    void showWaitOnly(const uint8_t *,MiniIOSurface **);
    void finishSwapLocked(){assert(fSwapLock->depth==1);finished++;}
    void swapEnded(uint32_t,bool shown){assert(!shown);dropped++;}
    void frameInfoDone(uint32_t,uint64_t shown){assert(!shown);frameInfo++;}
};
'''
extra=prefix+g.function(pacing,"IOMobileFramebuffer::waitDrawn")+g.function(pacing,"IOMobileFramebuffer::waitDrawnUntil")+g.function(driver,"IOMobileFramebuffer::waitSwapDrawn")
extra+="\nvoid IOMobileFramebuffer::showWaitOnly(const uint8_t * swap, MiniIOSurface ** surfaces) {\n"
extra+="uint32_t swap_id=swapWord(swap,SWAP_ID);uint64_t began=mach_absolute_time();\n"+show[begin:end]+"\n++presented;\n}\n"
extra+=r'''
static uint64_t retire[10];
static unsigned checks[10];
static bool scripted(uint32_t f){assert(f<10);checks[f]++;return now>=retire[f];}
static void frameCase(bool irq) {
    reset(); mock_irq_sleep=irq; pause_calls=0; pause_max_end=0; watchdogs=0; flip.pending=true; waffle=true;
    memset(checks,0,sizeof(checks)); done_hook=scripted;
    MiniIOSurface s[4]{};
    MiniIOSurface *surfs[]={&s[0],&s[1],&s[2],&s[3]};
    uint8_t swap[0x80]{};
    for(unsigned i=0;i<4;++i){s[i].drawn=i+1;uint32_t id=i+7;memcpy(swap+SWAP_SURFACE(i),&id,4);}
    retire[1]=190*NSEC_PER_MSEC;retire[2]=360*NSEC_PER_MSEC;retire[3]=501*NSEC_PER_MSEC;retire[4]=900*NSEC_PER_MSEC;
    IOMobileFramebuffer fb;
    fb.showWaitOnly(swap,surfs);
    assert(now==500*NSEC_PER_MSEC && pause_max_end<=now && watchdogs>0);
    assert(fb.dropped==1&&fb.finished==1&&fb.frameInfo==1&&fb.presented==0);
    assert(s[0].cpuSyncedFence==1&&s[1].cpuSyncedFence==2&&s[2].cpuSyncedFence==0&&s[3].cpuSyncedFence==0&&checks[4]==0);
    /* A later complete swap may present; no stale fence marked and no release here. */
    for(unsigned i=0;i<4;++i){retire[i+1]=now;assert(s[i].held==1);}
    fb.showWaitOnly(swap,surfs); assert(fb.presented==1&&fb.dropped==1&&s[3].cpuSyncedFence==4);
    /* A fresh swap with the last fence completing exactly at the shared expiry. */
    now=0; flip.pending=false; retire[1]=100*NSEC_PER_MSEC;retire[2]=200*NSEC_PER_MSEC;
    retire[3]=300*NSEC_PER_MSEC;retire[4]=500*NSEC_PER_MSEC;
    fb.showWaitOnly(swap,surfs);assert(fb.presented==2&&now==500*NSEC_PER_MSEC);
    /* A missing / invalid later planar surface prevents all waiting. */
    now=0;surfs[3]=nullptr;unsigned calls=pause_calls;fb.showWaitOnly(swap,surfs);
    assert(fb.dropped==2&&now==0&&pause_calls==calls);surfs[3]=&s[3];s[3].info.planeCount=2;planarValid=false;
    fb.showWaitOnly(swap,surfs);assert(fb.dropped==3&&now==0&&pause_calls==calls);
    planarValid=true;s[3].info.planeCount=0;
    ready=false;fb.showWaitOnly(swap,surfs);assert(fb.dropped==4&&fb.fGPUStopSaid&&now==0);
    ready=true;gGPUReported=false;for(unsigned i=1;i<=4;++i) retire[i]=0;
    fb.showWaitOnly(swap,surfs);assert(fb.presented==3);
    /* GPU resubmits while lock yielded: never stamp an unfinished newer fence. */
    reset();mock_irq_sleep=irq;now=0;s[0].drawn=1;s[0].cpuSyncedFence=0;flip.pending=false;
    static MiniIOSurface *mutated;mutated=&s[0];
    done_hook=[](uint32_t f){
        if(f==1&&now>=250*NSEC_PER_MSEC){mutated->drawn=2;return true;}
        return false;
    };
    assert(!MiniIOSurfaceDrawnUntil(&s[0],500*NSEC_PER_MSEC)&&now==500*NSEC_PER_MSEC&&s[0].cpuSyncedFence==0);
    done_hook=scripted;retire[2]=now;assert(MiniIOSurfaceDrawnUntil(&s[0],now)&&s[0].cpuSyncedFence==2);
    /* Less than one microsecond left: don't request an extra IRQ sleep. */
    s[0].drawn=3;retire[3]=now+2*NSEC_PER_MSEC;calls=pause_calls;
    assert(!MiniIOSurfaceDrawnUntil(&s[0],now+999)&&calls==pause_calls);
}
static void waveDeadlineTests(){
    frameCase(false);frameCase(true);
    // Confirm compatibility: K90 still takes the existing per-surface policy.
    reset();mock_irq_sleep=false;waffle=false;flip.pending=false;done_hook=scripted;
    MiniIOSurface s[2]{};s[0].drawn=1;s[1].drawn=2;
    MiniIOSurface *surfs[]={&s[0],&s[1],nullptr,nullptr};
    uint8_t swap[0x80]{};retire[1]=400*NSEC_PER_MSEC;retire[2]=800*NSEC_PER_MSEC;
    IOMobileFramebuffer fb;fb.showWaitOnly(swap,surfs);assert(fb.presented==1&&now>=800*NSEC_PER_MSEC);
    waffle=true;mock_irq_sleep=false;reset();
    puts("PASS: shared swap deadline, poll+IRQ clamp, exact-expiry, invalid layers, stop/recovery, resubmit and K90 compatibility");
}
'''
h=h.replace("int main() {",extra+"\nint main() {\n    waveDeadlineTests();")
with tempfile.TemporaryDirectory(prefix="wave32-fb-shared-deadline-") as d:
    g.execute(h,Path(d),"shared-deadline")
    old="waitDrawnUntil(s, deadline) : waitDrawn(s)"
    assert h.count(old)==1
    g.execute(h.replace(old,"waitDrawnUntil(s, mach_absolute_time() + allowance) : waitDrawn(s)"),
              Path(d),"restarted-layer-budget",expect_success=False)
    old1="if (us < longest) longest = (uint32_t)us;"
    old2="if (us < poll) poll = (uint32_t)us;"
    assert h.count(old1)==1 and h.count(old2)==1
    g.execute(h.replace(old1,"").replace(old2,""),Path(d),"unclamped-final-irq-sleep",expect_success=False)
    print("PASS: restarting a later layer or ignoring the final IRQ sleep bound fails the regression")
