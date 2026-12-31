#!/usr/bin/env python3
"""Offline real-source normal PCM submission/clock test (synthetic integer samples only)."""
import argparse
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def function(text, name):
    match = re.search(r"^static [^\n]+\n" + re.escape(name) + r"\(", text, re.M)
    assert match, name
    start = match.start()
    end = text.index("{", match.end()) + 1
    depth = 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end] + "\n"


def extract(root):
    dev = root / "xnu/files/bsd/dev/annibale"
    audio = (dev / "annibale_audio.c").read_text(encoding="utf-8")
    reach = (dev / "annibale_audio_reach.c").read_text(encoding="utf-8")
    header = (root / "xnu/files/bsd/sys/annibale_audio.h").read_text(encoding="utf-8")
    definitions = []
    for source, names in (
        (audio, "CHUNK_FRAMES|QUIET_MS|SILENCE"),
        (reach, "RATE|CHANNELS|PERIOD_FRAMES|RING_FRAMES|RING_MASK|PRIME_FRAMES|FADE_IN_FRAMES|RESTART_MS|FADE_OUT_FRAMES"),
        (header, "ANNIBALE_AUDIO_RATE|ANNIBALE_AUDIO_CHANNELS|ANNIBALE_AUDIO_FRAME"),
    ):
        definitions += re.findall(r"^#define (?:" + names + r")\b.*$", source, re.M)
    sink_type = re.search(r"^typedef uint32_t \(\*annibale_audio_sink_t\).*?;$", header, re.M)
    assert sink_type
    stream_start = reach.index("static struct {\n\tbool playing")
    stream_end = reach.index("} stream;", stream_start) + len("} stream;")
    # Optional fixed production symbol for the new per-write logical identity.
    sequence = re.search(r"^static uint64_t audio_write_sequence;.*$", audio, re.M)
    return (
        "\n".join(definitions) + "\n" + sink_type.group() + "\n"
        + reach[stream_start:stream_end] + "\n"
        + (sequence.group() + "\n" if sequence else "")
        + function(reach, "reach_audio_sink")
        + function(reach, "take_period")
        + "static annibale_audio_sink_t audio_sink;\n"
        + function(audio, "audio_play") + function(audio, "audio_write")
    )


HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_MSEC 1000000ULL
#define __DEVOLATILE(t,p) ((t)(uintptr_t)(p))
typedef void * event_t;
typedef ssize_t user_ssize_t;
#ifdef _WIN32
typedef char * caddr_t;
#endif

static uint64_t ticks=1;
static uint64_t mach_absolute_time(void) { return ticks; }
// Deliberately nonidentity mach timebase; period expectations are in nanoseconds.
static void absolutetime_to_nanoseconds(uint64_t d, uint64_t *ns) { *ns=d*125u/3u; }
static void set_ns(uint64_t ns) { ticks=ns*3u/125u; }
static const uint64_t start_ns=1000000000ULL;

static int audio_lock, spin, lock_depth, spin_depth;
static void *audio_spin_lock=&spin;
static void lck_mtx_lock(int *m) { (void)m; if(lock_depth++) abort(); }
static void lck_mtx_unlock(int *m) { (void)m; if(--lock_depth) abort(); }
static void lck_spin_lock(void *m) { (void)m; if(spin_depth++) abort(); }
static void lck_spin_unlock(void *m) { (void)m; if(--spin_depth) abort(); }
static void thread_wakeup(event_t e) {(void)e;}
static void clock_interval_to_deadline(uint64_t a,uint64_t b,uint64_t *d){*d=a*b;}
static void thread_call_enter_delayed(void *c,uint64_t d){(void)c;(void)d;}
static bool rec_fed=true, rec_mic=false;
static void audio_record(const int16_t *p,uint32_t n){(void)p;(void)n;abort();}

static uint64_t stretch_first,stretch_last,stretch_frames,stretch_latest,stretch_sound,stretch_lost;
static uint32_t stretch_peak;
static void *report_call;
static bool report_armed;
static bool reach_write_failed, reach_sound_wake;
static uint32_t in_flight_mask, ring_head, ring_tail;
// Enough synthetic storage for normal production ring; the actual size is checked below.
static int16_t ring_data[2*32768];
static int16_t *ring_storage=ring_data;

struct uio {
    const uint8_t *data;
    size_t length, offset, fail_at;
    bool interleave;
};
static int audio_write(dev_t, struct uio *, int);
static bool take_period(int16_t *,uint32_t);
static user_ssize_t uio_resid(struct uio *u) { return (user_ssize_t)(u->length-u->offset); }
static unsigned nested_count, nested_written;
static uint64_t delay_second_chunk_ns;
static bool drain_during_delay;
static int uiomove(caddr_t out,int n,struct uio *u) {
    if(lock_depth || spin_depth) abort();
    if (u->offset>=u->fail_at) return EFAULT;
    if(delay_second_chunk_ns && u->offset==4096) {
        const uint64_t delay=delay_second_chunk_ns;
        delay_second_chunk_ns=0;
        if(drain_during_delay) {
            // Ordinary 20 ms consumer periods while the producer's second copy stalls.
            int16_t out[1920];
            for(uint64_t t=20000000;t<delay;t+=20000000) {
                set_ns(start_ns+t);
                (void)take_period(out,960);
            }
        }
        set_ns(start_ns+delay);
    }
    if(u->interleave && u->offset==4096) {
        u->interleave=false;
        int16_t samples[512*2];
        for(unsigned i=0;i<512;++i) {samples[2*i]=2600;samples[2*i+1]=-2600;}
        struct uio nested={(const uint8_t *)samples,sizeof samples,0,SIZE_MAX,false};
        if(audio_write(0,&nested,0)!=0) abort();
        nested_count++;
        nested_written+=nested.offset/4;
    }
    if(n<0 || (size_t)n>u->length-u->offset) abort();
    memcpy(out,u->data+u->offset,n); u->offset+=n;
    return 0;
}
#include "ordinary_audio.inc"

_Static_assert(sizeof(ring_data)/sizeof(ring_data[0])==RING_FRAMES*CHANNELS,"synthetic ring geometry");
static unsigned total, failed;
static void check(bool ok,const char *name,unsigned arg) {
    total++;
    if(!ok) {failed++;printf("FAIL %s (%u)\n",name,arg);}
    else printf("PASS %s (%u)\n",name,arg);
}
static void reset(void) {
    memset(&stream,0,sizeof stream);
    memset(ring_data,0,sizeof ring_data);
    stretch_first=stretch_last=stretch_frames=stretch_latest=stretch_sound=stretch_lost=stretch_peak=0;
    ring_head=ring_tail=0;
    report_armed=reach_sound_wake=reach_write_failed=false;
    nested_count=nested_written=0;
    delay_second_chunk_ns=0; drain_during_delay=false;
    audio_sink=reach_audio_sink;
    ring_storage=ring_data;
    set_ns(start_ns);
}
static int submit(unsigned n,int16_t sample,size_t fail_at,bool interleave,size_t *consumed) {
    int16_t *pcm=malloc((size_t)n*ANNIBALE_AUDIO_FRAME);
    if (!pcm) abort();
    for(unsigned i=0;i<n;++i) { pcm[2*i]=sample;pcm[2*i+1]=-sample; }
    struct uio u={(const uint8_t *)pcm,(size_t)n*ANNIBALE_AUDIO_FRAME,0,fail_at,interleave};
    int error=audio_write(0,&u,0);
    *consumed=u.offset/ANNIBALE_AUDIO_FRAME;
    free(pcm);
    return error;
}
static bool ordinary_submit(unsigned n,int16_t sample) {
    size_t consumed=0;
    return submit(n,sample,SIZE_MAX,false,&consumed)==0 && consumed==n;
}
static uint64_t duration(unsigned frames) {return (uint64_t)frames*NSEC_PER_SEC/RATE;}
static void continuous(unsigned frames) {
    reset();
    bool ok=ordinary_submit(frames,1200);
    const uint64_t period=duration(PERIOD_FRAMES), interval=duration(frames);
    int16_t out[2*PERIOD_FRAMES];
    uint64_t time=period;
    for(;time<interval;time+=period) {
        set_ns(start_ns+time);
        (void)take_period(out,PERIOD_FRAMES);
    }
    const unsigned remaining=ring_head-ring_tail;
    // At this point the prior logical block has a legitimate unread tail.
    if(!remaining || remaining>PERIOD_FRAMES || stream.gaps || !stream.playing) abort();
    set_ns(start_ns+interval);
    ok=ok && ordinary_submit(frames,1200);
    bool joint=stream.joint;
    unsigned previous=ring_tail;
    set_ns(start_ns+time);
    (void)take_period(out,PERIOD_FRAMES);
    bool full=(ring_tail-previous==PERIOD_FRAMES);
    for(unsigned i=0;i<PERIOD_FRAMES;++i) full=full && out[2*i]==1200 && out[2*i+1]==-1200;
    previous=ring_tail;
    set_ns(start_ns+time+period);
    (void)take_period(out,PERIOD_FRAMES);
    full=full && ring_tail-previous==PERIOD_FRAMES;
    for(unsigned i=0;i<PERIOD_FRAMES;++i) full=full && out[2*i]==1200 && out[2*i+1]==-1200;
    printf("cadence n=%u old_tail=%u joint=%u gaps=%u full_output=%u lost=%llu\n",
        frames,remaining,joint,stream.gaps,full,(unsigned long long)stretch_lost);
    check(ok && !joint && full && !stream.gaps && !stretch_lost,"continuous_write",frames);
}
static void genuine_gap(unsigned frames) {
    reset();
    bool ok=ordinary_submit(frames,900);
    const uint32_t boundary=ring_head;
    set_ns(start_ns+duration(frames)+(RESTART_MS+2)*NSEC_PER_MSEC);
    ok=ok && ordinary_submit(1024,1200);
    check(ok && stream.joint && stream.joint_at==boundary,"genuine_logical_gap",frames);
}
static void small_and_separate(void) {
    reset();
    bool ok=ordinary_submit(512,1200);
    set_ns(start_ns+duration(512));
    ok=ok&&ordinary_submit(512,1200);
    check(ok && !stream.joint && stream.written==512,"ordinary_small_writes",512);
    reset();
    ok=ordinary_submit(1024,1200) && ordinary_submit(512,1200);
    set_ns(start_ns+duration(512)+(RESTART_MS+2)*NSEC_PER_MSEC);
    ok=ok&&ordinary_submit(256,1200);
    check(ok && stream.joint && stream.joint_at==1536,"adjacent_syscalls_not_merged",512);
}
static void failed_copy(void) {
    reset(); size_t consumed=0;
    int error=submit(4096,1200,2048u*ANNIBALE_AUDIO_FRAME,false,&consumed);
    unsigned offered=stream.written;
    bool ok=error==EFAULT && consumed==2048 && ring_head==2048 &&
        stretch_frames==2048 && offered==2048 && !stretch_lost;
    set_ns(start_ns+duration(2048)+(RESTART_MS-5)*NSEC_PER_MSEC);
    bool continued=ordinary_submit(1024,1200);
    printf("partial copy observed successful=%zu paced_frames=%u next_joint=%u\n",
        consumed,offered,stream.joint);
    check(ok && continued && !stream.joint,"partial_copy_uses_only_successful_frames",2048);
    reset();
    error=submit(4096,1200,2048u*ANNIBALE_AUDIO_FRAME,false,&consumed);
    set_ns(start_ns+duration(2048)+(RESTART_MS+2)*NSEC_PER_MSEC);
    ok=error==EFAULT && consumed==2048 && ordinary_submit(1024,1200);
    check(ok && stream.joint && stream.joint_at==2048,"partial_copy_real_gap",2048);
}
static void interleaved(void) {
    reset(); size_t consumed=0;
    bool ok=submit(2048,1200,SIZE_MAX,true,&consumed)==0 && consumed==2048 &&
        nested_count==1 && nested_written==512 && ring_head==2560 && stream.written==1024;
    for(unsigned i=0;i<2560;++i) {
        int16_t v=(i>=1024 && i<1536)?2600:1200;
        ok=ok && ring_data[i*2]==v && ring_data[i*2+1]==-v;
    }
    set_ns(start_ns+duration(1024)+(RESTART_MS+2)*NSEC_PER_MSEC);
    ok=ok && ordinary_submit(512,1200);
    check(ok && stream.joint && stream.joint_at==2560,"interleaved_writes_preserve_order",2560);
}
static void delayed_copy(void) {
    const uint64_t delay=150*NSEC_PER_MSEC;
    reset(); delay_second_chunk_ns=delay;
    bool ok=ordinary_submit(2048,1200);
    bool first_joint=stream.joint;
    set_ns(start_ns+delay+NSEC_PER_MSEC);
    bool next=ordinary_submit(1024,1200);
    check(ok && next && !first_joint && !stream.joint && ring_head==3072,
        "copy_delay_with_backlog_then_immediate_write",2048);
    reset(); delay_second_chunk_ns=delay;
    ok=ordinary_submit(2048,1200);
    set_ns(start_ns+delay+duration(1024)+(RESTART_MS+2)*NSEC_PER_MSEC);
    next=ordinary_submit(1024,1200);
    check(ok && next && stream.joint && stream.joint_at==2048,
        "real_gap_after_delayed_tail",2048);
    reset(); delay_second_chunk_ns=delay; drain_during_delay=true;
    ok=ordinary_submit(2048,1200);
    check(ok && stream.gaps>0 && ring_tail==1024 && ring_head==2048,
        "actual_underrun_during_copy_not_hidden",2048);
}
static void dropped_and_absent(void) {
    reset();
    bool ok=ordinary_submit(RING_FRAMES-256,1200);
    ok=ok && ordinary_submit(2048,1200);
    check(ok && ring_head==RING_FRAMES && stretch_lost==1792 &&
        stretch_frames==RING_FRAMES-256+2048,"ring_full_drop_no_retry",1792);
    reset(); audio_sink=NULL;
    ok=ordinary_submit(2048,1200);
    check(ok && ring_head==0 && stretch_frames==2048,"no_sink_consumed_pcm_not_played",2048);
    printf("known telemetry limit: no sink submitted=%llu lost-field=%llu\n",
        (unsigned long long)stretch_frames,(unsigned long long)stretch_lost);
}
static void kernel_tests(void) {
    continuous(4096); continuous(5000); continuous(6144); continuous(8192); continuous(16383); continuous(16384);
    genuine_gap(512); genuine_gap(8192); small_and_separate(); failed_copy(); interleaved(); delayed_copy(); dropped_and_absent();
}
"""

PLUGIN = r"""
// Optional ordinary HAL DoIO fragment. Minimal non-platform type and stream mocks.
#include <stdatomic.h>
#include <pthread.h>
typedef void *AudioServerPlugInDriverRef;
typedef uint32_t AudioObjectID;
typedef uint32_t UInt32;
typedef uint64_t UInt64;
typedef int OSStatus;
typedef void AudioServerPlugInIOCycleInfo;
#define ANNIBALE_AUDIO_ROUTE_SPEAKER 0u
#define ANNIBALE_AUDIO_ROUTE_RECEIVER 1u
enum { kAudioHardwareBadObjectError=-1, kAudioHardwareUnspecifiedError=-2,
 kAudioServerPlugInIOOperationReadInput=1, kAudioServerPlugInIOOperationWriteMix=2,
 OBJECT_SPEAKER=2, OBJECT_SPEAKER_OUTPUT=3, OBJECT_SPEAKER_INPUT=4, OBJECT_CODEC_INPUT=9, OBJECT_ACTUATOR_OUTPUT=7,
 OBJECT_RECEIVER=12, OBJECT_RECEIVER_OUTPUT=13, OBJECT_LAST=16 };
struct device { AudioObjectID object; AudioObjectID output; AudioObjectID input; UInt32 input_channels; };
static const struct device speaker={OBJECT_SPEAKER,OBJECT_SPEAKER_OUTPUT,OBJECT_SPEAKER_INPUT,2},
    receiver={OBJECT_RECEIVER,OBJECT_RECEIVER_OUTPUT,0,0},
    codec={0,0,OBJECT_CODEC_INPUT,4}, actuator={0,OBJECT_ACTUATOR_OUTPUT,0,0};
static const struct device *device_of(AudioObjectID s) {
    if(s==OBJECT_SPEAKER_OUTPUT || s==OBJECT_SPEAKER_INPUT) return &speaker;
    if(s==OBJECT_RECEIVER_OUTPUT) return &receiver;
    if(s==OBJECT_CODEC_INPUT) return &codec;
    if(s==OBJECT_ACTUATOR_OUTPUT) return &actuator;
    return NULL;
}
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool inactive[OBJECT_LAST + 1];
static _Atomic uint32_t output_route = ANNIBALE_AUDIO_ROUTE_SPEAKER;
static bool output_route_to_kernel(uint32_t r) { atomic_store_explicit(&output_route, r, memory_order_release); return true; }
static void codec_read(void *p,UInt32 n){memset(p,0,n*8);}
static void actuator_write(void *p,UInt32 n){(void)p;(void)n;}
static int sink=7;
static UInt64 written,refused;
static ssize_t forced;
static unsigned calls;
static bool kernel_mode;
static ssize_t ordinary_write(int fd,const void *buffer,size_t n) {
    (void)fd; calls++;
    if(!kernel_mode) return forced;
    struct uio u={buffer,n,0,SIZE_MAX,false};
    int err=audio_write(0,&u,0);
    return err && !u.offset ? -1 : (ssize_t)u.offset;
}
#define write ordinary_write
#include "ordinary_plugin.inc"
#undef write
static void hal_tests(void) {
    const ssize_t values[]={16,8,3,0,-1};
    const unsigned lost[]={0,2,4,4,4};
    int16_t samples[8]={0};
    for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i){
        written=refused=calls=0; sink=7; forced=values[i]; kernel_mode=false;
        OSStatus status=do_io_operation(NULL,0,OBJECT_SPEAKER_OUTPUT,0,
            kAudioServerPlugInIOOperationWriteMix,4,NULL,samples,NULL);
        check(status==(i?kAudioHardwareUnspecifiedError:0) && written==4 &&
            refused==lost[i] && calls==1,"hal_real_short_or_failed_write",i);
    }
    written=refused=calls=0;sink=-1;
    OSStatus status=do_io_operation(NULL,0,OBJECT_SPEAKER_OUTPUT,0,
        kAudioServerPlugInIOOperationWriteMix,4,NULL,samples,NULL);
    check(status==kAudioHardwareUnspecifiedError && written==4 && refused==4 && !calls,"hal_no_fd_no_write",0);
    reset(); audio_sink=NULL; written=refused=calls=0; sink=7; kernel_mode=true;
    status=do_io_operation(NULL,0,OBJECT_SPEAKER_OUTPUT,0,
        kAudioServerPlugInIOOperationWriteMix,4,NULL,samples,NULL);
    check(status==0 && written==4 && refused==0 && calls==1 &&
        stretch_frames==4 && !ring_head,"hal_consumed_not_audible_without_sink",0);
}
"""

def run(args, directory):
    folder=Path(directory)
    folder.mkdir(parents=True,exist_ok=True)
    (folder/"ordinary_audio.inc").write_text(extract(args.source_root),encoding="utf-8")
    code=HARNESS
    if args.plugin_source:
        plug=function(args.plugin_source.read_text(encoding="utf-8"),"do_io_operation")
        (folder/"ordinary_plugin.inc").write_text(plug,encoding="utf-8")
        code+=PLUGIN
    code+="\nint main(void) { kernel_tests();" + (" hal_tests();" if args.plugin_source else "") + (
        ' printf("ordinary PCM submission: %u/%u passed\\n",total-failed,total); return failed?1:0; }\\n'
    )
    # A final line terminator, not the literal escape after the closing brace.
    code=code.removesuffix("\\n")+"\n"
    source=folder/"ordinary_pcm.c"
    source.write_text(code,encoding="utf-8")
    binary=folder/("ordinary_pcm.exe" if os.name=="nt" else "ordinary_pcm")
    cmd=[os.environ.get("CC","clang"),"-std=gnu11","-O2","-Wall","-Wextra","-Werror","-g"]
    if not args.no_sanitize:
        cmd+=["-fsanitize=address,undefined","-fno-sanitize-recover=all"]
    subprocess.run(cmd+[str(source),"-o",str(binary)],check=True)
    return subprocess.run([str(binary)]).returncode


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source-root",type=Path,default=ROOT)
    p.add_argument("--plugin-source",type=Path,help="optional separately applied ordinary audio_plugin.c")
    p.add_argument("--artifacts",type=Path,help="retain extracted source, compiled offline test executable")
    p.add_argument("--no-sanitize",action="store_true")
    args=p.parse_args()
    if args.artifacts:
        return run(args,args.artifacts)
    with tempfile.TemporaryDirectory(prefix="audio-write-cadence-") as folder:
        return run(args,folder)
if __name__=="__main__":
    raise SystemExit(main())
