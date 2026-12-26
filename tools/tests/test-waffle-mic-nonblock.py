"""OnePlus PCM read timing contract, production function with inert host mocks."""
from pathlib import Path
import os,re,shutil,subprocess,sys,tempfile
ROOT=Path(__file__).resolve().parents[2]
source=Path(sys.argv[1]) if len(sys.argv)==2 else ROOT/'xnu/files/bsd/dev/annibale/annibale_waffle_mic.inc'
s=source.read_text(encoding="utf8")
m=re.search(r'static int\s+waffle_mic_read\([^;]*?\)\s*\{',s);assert m
e,d=m.end(),1
while d:
    d+=(s[e]=="{")-(s[e]=="}");e+=1
fn=s[m.start():e]
fixture=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#define IO_NDELAY 1
#define MIC_RATE 48000u
#define MIC_PERIOD_FRAMES 8u
#define MIC_RING_MASK 63u
#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_MSEC 1000000ULL
typedef long long user_ssize_t;
typedef char *caddr_t;
typedef void *event_t;
struct uio {long long resid;int16_t output[128];unsigned moved;};
static int16_t storage[64],*wmic_ring=storage;
static uint32_t wmic_ring_head,wmic_ring_tail,wmic_mode=4,wmic_cap_error;
static uint64_t wmic_last_read_ns,wmic_last_block_ns;
static bool wmic_graphs_started=true,wmic_primed,contended;
static unsigned wmic_open_clients=1,tries,blocking_locks,unlocks,wakes,starts,sleeps;
static int wmic_lock,*wmic_ring_lock=&wmic_lock;
static bool mutex_locked,spin_locked;
static uint64_t mach_absolute_time(void){return 100;}
static void absolutetime_to_nanoseconds(uint64_t v,uint64_t *out){*out=v;}
static bool __attribute__((unused)) lck_mtx_try_lock(int *p){assert(p==&wmic_lock);tries++;if(contended)return false;assert(!mutex_locked);mutex_locked=true;return true;}
static void lck_mtx_lock(int *p){assert(p==&wmic_lock);blocking_locks++;assert(!mutex_locked && !contended);mutex_locked=true;}
static void lck_mtx_unlock(int *p){assert(p==&wmic_lock&&mutex_locked);mutex_locked=false;unlocks++;}
static void lck_spin_lock(int *p){assert(p==wmic_ring_lock&&!spin_locked);spin_locked=true;}
static void lck_spin_unlock(int *p){assert(p==wmic_ring_lock&&spin_locked);spin_locked=false;}
static bool wmic_start_pipeline(void){assert(mutex_locked);starts++;wmic_graphs_started=true;return true;}
static void thread_wakeup(event_t e){assert(e==(event_t)&wmic_open_clients);wakes++;}
static void wmic_sleep_us(uint32_t n){(void)n;sleeps++;}
static user_ssize_t uio_resid(struct uio *u){return u->resid;}
static int uiomove(caddr_t ptr,int n,struct uio *u){
    assert(n>=0 && n%2==0&&n<=u->resid);
    memcpy(&u->output[u->moved],ptr,(size_t)n);u->moved+=(unsigned)n/2;u->resid-=n;return 0;
}
PRODUCTION
int main(int argc,char **argv){
    assert(argc==2);struct uio u={.resid=8};
    for(unsigned i=0;i<64;i++)storage[i]=(int16_t)(i+10);
    if(!strcmp(argv[1],"busy-nonblock")){
        contended=true;wmic_ring_head=32;
        assert(waffle_mic_read(&u,IO_NDELAY)==EAGAIN);
        assert(tries==1&&!blocking_locks&&!unlocks&&!starts&&!sleeps&&!u.moved&&wmic_ring_tail==0);
    }else if(!strcmp(argv[1],"startup-nonblock")){
        wmic_graphs_started=false;wmic_cap_error=1;
        assert(waffle_mic_read(&u,IO_NDELAY)==EAGAIN);
        assert(tries==1&&!blocking_locks&&unlocks==1&&wakes==1&&!starts&&!u.moved&&!sleeps&&wmic_cap_error==0);
    }else if(!strcmp(argv[1],"data-nonblock")){
        wmic_ring_head=16;
        assert(waffle_mic_read(&u,IO_NDELAY)==0 && u.moved==4 && u.resid==0);
        assert(wmic_primed && tries==1 && !blocking_locks && !sleeps);
        for(unsigned i=0;i<4;i++)assert(u.output[i]==10+(int)i);
    }else if(!strcmp(argv[1],"empty-nonblock")){
        assert(waffle_mic_read(&u,IO_NDELAY)==EAGAIN && !u.moved && !wmic_primed && !sleeps);
    }else if(!strcmp(argv[1],"short-nonblock")){
        wmic_primed=true;wmic_ring_head=2;
        assert(waffle_mic_read(&u,IO_NDELAY)==0&&u.moved==2&&u.resid==4&&!sleeps);
        assert(u.output[0]==10&&u.output[1]==11);
    }else if(!strcmp(argv[1],"blocking")){
        wmic_graphs_started=false;
        assert(waffle_mic_read(&u,0)==0&&u.moved==4&&u.resid==0);
        assert(starts==1&&blocking_locks==1&&!tries);
        for(unsigned i=0;i<4;i++)assert(u.output[i]==0);
    }else return 2;
    assert(wmic_last_read_ns==100&&!mutex_locked&&!spin_locked);
    puts("ordinary microphone read contract");return 0;
}
'''
cc=os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
fails=[]
with tempfile.TemporaryDirectory(prefix="waffle-mic-nonblock-") as tmp:
    p=Path(tmp);c=p/"fixture.c";exe=p/"fixture.exe";c.write_text(fixture.replace("PRODUCTION",fn),encoding="utf8")
    subprocess.run([cc,"-std=gnu11","-Wall","-Wextra","-Werror","-O2",str(c),"-o",str(exe)],check=True)
    for case in ("busy-nonblock","startup-nonblock","data-nonblock","empty-nonblock","short-nonblock","blocking"):
        r=subprocess.run([str(exe),case],capture_output=True,text=True,timeout=10)
        print(("PASS " if r.returncode==0 else "FAIL ")+case)
        if r.returncode:fails.append(case)
assert not fails,fails
print("PASS: ordinary microphone nonblocking lock contract")
