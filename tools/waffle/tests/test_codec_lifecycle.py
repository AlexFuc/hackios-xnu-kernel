"""Test actual applied ordinary audio plugin lifecycle against mocked fds.

Argument is an isolated source root containing userland/src/services; no
Apple framework, physical microphone, audio recording, or device I/O.
"""
from pathlib import Path
import os,re,shutil,subprocess,sys,tempfile

def main(root_path):
    src=Path(root_path)/"userland/src/services"
    audio=(src/"audio_plugin.c").read_text(encoding="utf8")
    codec=(src/"audio_plugin_codec.inc").read_text(encoding="utf8")
    def function(text,name,optional=False):
        pat=r'static (?:OSStatus|bool)\s+'+name+r'\([^;]*?\)\s*\{'
        m=re.search(pat,text)
        if optional and m is None:return ""
        assert m,name
        end,depth=m.end(),1
        while depth:
            depth+=(text[end]=="{")-(text[end]=="}")
            end+=1
        return text[m.start():end]
    begin=codec.index("static pthread_mutex_t codec_lifecycle_lock") if "static pthread_mutex_t codec_lifecycle_lock" in codec else codec.index("static pthread_mutex_t mic_lock")
    block=codec[begin:];end=block.index("\n}",block.index("codec_read("))+2
    block=block[:end]
    code=fixture.replace("CODEC\n",block+"\n").replace("AUDIO\n",function(audio,"speaker_ensure_sink_locked",True)+"\n"+function(audio,"initialize")+"\n"+function(audio,"start_io")+"\n"+function(audio,"stop_io")+"\n")
    cc=os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
    cases=("multi","open-failure","open-stop","close-start","read-stop","parallel-read","speaker","speaker-fallback","speaker-failure","speaker-recover","receiver-recover","speaker-open-stop")
    fails=[]
    with tempfile.TemporaryDirectory(prefix="waffle-audio-lifecycle-") as tmp:
        p=Path(tmp);c=p/"t.c";exe=p/"t.exe";c.write_text(code,encoding="utf8")
        subprocess.run([cc,"-std=gnu11","-Wall","-Wextra","-Werror","-O2",str(c),"-pthread","-o",str(exe)],check=True)
        for case in cases:
            run=subprocess.run([str(exe),case],capture_output=True,text=True,timeout=10)
            print(("PASS " if run.returncode==0 else "FAIL ")+case)
            if run.returncode:fails.append(case)
    assert not fails,fails
    print("PASS: ordinary audio startup/stop/PCM read with mock fds")
fixture=r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#define __unused __attribute__((unused))
#define ANNIBALE_AUDIO_RATE 48000u
#define CODEC_CHANNELS 4
#define ANNIBALE_AUDIO_DEVICE "mock fallback"
#define ANNIBALE_AUDIO_ROUTE_SPEAKER 0u
#define ANNIBALE_AUDIO_ROUTE_RECEIVER 1u
#define OBJECT_CODEC 1
#define OBJECT_SPEAKER 2
#define OBJECT_RECEIVER 3
#define kAudioHardwareBadObjectError -1
#define kAudioHardwareUnspecifiedError -2
#define O_RDONLY 1
#define O_NONBLOCK 2
#define O_RDWR 4
#define O_WRONLY 8
typedef uint32_t UInt32,AudioObjectID;
typedef unsigned long long UInt64;
typedef int OSStatus,AudioServerPlugInDriverRef;
typedef int AudioServerPlugInHostRef;
typedef struct {unsigned numer,denom;} mach_timebase_info_data_t;
struct device {AudioObjectID object; unsigned running; UInt64 anchor,periods,seed;};
static struct device codec_dev={.object=OBJECT_CODEC},speaker_dev={.object=OBJECT_SPEAKER},receiver_dev={.object=OBJECT_RECEIVER};
static struct device *device_of(AudioObjectID id) {return id==OBJECT_CODEC?&codec_dev:id==OBJECT_SPEAKER?&speaker_dev:id==OBJECT_RECEIVER?&receiver_dev:NULL;}
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t speaker_lifecycle_lock __attribute__((unused))=PTHREAD_MUTEX_INITIALIZER;
static int sink=-1;
static _Atomic uint32_t output_route=UINT32_MAX;
static AudioServerPlugInHostRef host;
static double ticks_per_frame;
static unsigned volume_updates,route_updates,other_initializations;
static uint32_t last_route_sent=UINT32_MAX;
static void mach_timebase_info(mach_timebase_info_data_t *t){t->numer=t->denom=1;}
static bool output_route_to_fd(int fd,uint32_t route) __attribute__((unused));
static bool output_route_to_fd(int fd,uint32_t route){assert(fd>=0&&sink<0);route_updates++;volume_updates++;last_route_sent=route;atomic_store_explicit(&output_route,route,memory_order_release);return true;}
static void actuator_initialize(void){other_initializations++;}
static void codec_initialize(void){other_initializations++;}
static int mic=-1,mic_peak;
static UInt64 mic_frames,mic_heard,mic_short,written,refused;
static UInt64 mach_absolute_time(void){return 42;}
static void say(const char *msg, ...){(void)msg;}
static int fake_open(const char*,int);
static int fake_close(int);
static ssize_t fake_read(int,void*,size_t);
#define open fake_open
#define close fake_close
#define read fake_read
CODEC
AUDIO
/* Everything below is an ordinary synthetic resource scheduler. */
static pthread_mutex_t sim=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static unsigned opens,closes,reads;
static bool fd_live[128],fail_open,hold_open,hold_close,hold_read,fail_speaker_rdwr,hold_speaker_only;
static bool open_entered,close_entered,read_entered,start_attempted,start_finished,stop_attempted,stop_finished;
static bool release_open,release_close,release_read;
static int start_status,stop_status;
static void notify(void){pthread_cond_broadcast(&changed);}
static int fake_open(const char *path,int flags){
    bool speaker=flags==O_RDWR||flags==O_WRONLY;
    assert(path && (speaker||flags==(O_RDONLY|O_NONBLOCK)));
    pthread_mutex_lock(&sim);
    ++opens;open_entered=true;notify();
    while(hold_open&&!release_open&&(!hold_speaker_only||speaker))pthread_cond_wait(&changed,&sim);
    if(fail_open||(fail_speaker_rdwr&&flags==O_RDWR)){errno=EIO;pthread_mutex_unlock(&sim);return -1;}
    int fd=(int)opens+10;assert(fd<128&&!fd_live[fd]);fd_live[fd]=true;
    pthread_mutex_unlock(&sim);return fd;
}
static int fake_close(int fd){
    pthread_mutex_lock(&sim);assert(fd>=10&&fd<128&&fd_live[fd]);
    ++closes;close_entered=true;notify();
    while(hold_close&&!release_close)pthread_cond_wait(&changed,&sim);
    fd_live[fd]=false;
    pthread_mutex_unlock(&sim);return 0;
}
static ssize_t fake_read(int fd,void *buf,size_t bytes){
    pthread_mutex_lock(&sim);assert(fd>=10&&fd<128&&fd_live[fd]);
    ++reads;read_entered=true;notify();
    while(hold_read&&!release_read)pthread_cond_wait(&changed,&sim);
    assert(fd_live[fd]);
    pthread_mutex_unlock(&sim);
    if(bytes<2)return 0;
    int16_t *p=buf;p[0]=-1200;return 2;
}
static void wait_flag(bool *f){
    pthread_mutex_lock(&sim);while(!*f)pthread_cond_wait(&changed,&sim);pthread_mutex_unlock(&sim);
}
static void release(bool *f){
    pthread_mutex_lock(&sim);*f=true;notify();pthread_mutex_unlock(&sim);
}
static bool completed_during_hold(bool *f){
    pthread_mutex_lock(&sim);
    struct timespec t;timespec_get(&t,TIME_UTC);
    t.tv_nsec+=100000000;if(t.tv_nsec>=1000000000){t.tv_sec++;t.tv_nsec-=1000000000;}
    while(!*f && pthread_cond_timedwait(&changed,&sim,&t)==0){}
    bool done=*f;pthread_mutex_unlock(&sim);return done;
}
static void *start_op(void *u){
    (void)u;release(&start_attempted);start_status=start_io(0,OBJECT_CODEC,1);release(&start_finished);return NULL;
}
static void *stop_op(void *u){
    (void)u;release(&stop_attempted);stop_status=stop_io(0,OBJECT_CODEC,1);release(&stop_finished);return NULL;
}
static void *speaker_start_op(void *u){
    (void)u;release(&start_attempted);start_status=start_io(0,OBJECT_SPEAKER,1);release(&start_finished);return NULL;
}
static void *speaker_stop_op(void *u){
    (void)u;release(&stop_attempted);stop_status=stop_io(0,OBJECT_SPEAKER,1);release(&stop_finished);return NULL;
}
static void *read_op(void *u){
    (void)u;int16_t buf[12];codec_read(buf,3);
    assert(buf[0]==-1200&&buf[1]==-1200&&buf[2]==-300&&buf[3]==-1200);
    for(unsigned i=4;i<12;i++)assert(buf[i]==0);
    return NULL;
}
static void start_thread(pthread_t *t,void*(*fn)(void*)){assert(pthread_create(t,NULL,fn,NULL)==0);}
static void join(pthread_t t){assert(pthread_join(t,NULL)==0);}
static void assert_idle(void){
    assert(codec_dev.running==0 && mic==-1 && !mic_active_readers && !mic_closing);
    for(unsigned i=0;i<128;i++)assert(!fd_live[i]);
}
int main(int argc,char **argv){
    assert(argc==2);
    if(!strcmp(argv[1],"multi")){
        assert(start_io(0,OBJECT_CODEC,1)==0 && start_io(0,OBJECT_CODEC,2)==0);
        assert(codec_dev.running==2 && codec_dev.seed==1 && opens==1 && mic>=10);
        read_op(NULL);
        assert(mic_frames==3 && mic_heard==1 && mic_peak==1200);
        assert(stop_io(0,OBJECT_CODEC,1)==0 && codec_dev.running==1 && closes==0);
        assert(stop_io(0,OBJECT_CODEC,2)==0);assert_idle();
        int16_t zero[8];codec_read(zero,2);
        assert(mic_frames==3 && mic_heard==1);
        for(unsigned i=0;i<8;i++)assert(zero[i]==0);
        assert(start_io(0,OBJECT_CODEC,3)==0 && opens==2 && !mic_frames && !mic_heard);
        assert(stop_io(0,OBJECT_CODEC,3)==0);assert_idle();
    } else if(!strcmp(argv[1],"open-failure")){
        fail_open=true;assert(start_io(0,OBJECT_CODEC,1)!=0);
        assert(opens==2&&!codec_dev.seed&&!codec_dev.anchor);assert_idle();
        fail_open=false;assert(start_io(0,OBJECT_CODEC,1)==0&&codec_dev.running==1);
        assert(stop_io(0,OBJECT_CODEC,1)==0);assert_idle();
    } else if(!strcmp(argv[1],"open-stop")){
        pthread_t a,b;hold_open=true;start_thread(&a,start_op);wait_flag(&open_entered);
        start_thread(&b,stop_op);wait_flag(&stop_attempted);
        bool early=completed_during_hold(&stop_finished);
        release(&release_open);join(a);join(b);
        assert(!early&&start_status==0&&stop_status==0&&opens==1&&closes==1);assert_idle();
    } else if(!strcmp(argv[1],"close-start")){
        pthread_t a,b;assert(start_io(0,OBJECT_CODEC,1)==0);
        hold_close=true;start_thread(&a,stop_op);wait_flag(&close_entered);
        start_thread(&b,start_op);wait_flag(&start_attempted);
        bool early=completed_during_hold(&start_finished);
        release(&release_close);join(a);join(b);
        assert(!early&&start_status==0&&stop_status==0&&opens==2&&closes==1&&codec_dev.running==1&&mic>=10);
        assert(stop_io(0,OBJECT_CODEC,1)==0);assert_idle();
    } else if(!strcmp(argv[1],"read-stop")){
        pthread_t a,b;assert(start_io(0,OBJECT_CODEC,1)==0);
        hold_read=true;start_thread(&a,read_op);wait_flag(&read_entered);
        start_thread(&b,stop_op);wait_flag(&stop_attempted);
        bool early=completed_during_hold(&stop_finished);
        pthread_mutex_lock(&mic_lock);bool closing=mic_closing;pthread_mutex_unlock(&mic_lock);
        assert(!early&&closing);
        int16_t zero[8];codec_read(zero,2);
        for(unsigned i=0;i<8;i++)assert(zero[i]==0);
        release(&release_read);join(a);join(b);
        assert(mic_frames==3&&mic_heard==1&&mic_peak==1200&&reads==1&&closes==1);assert_idle();
        assert(start_io(0,OBJECT_CODEC,2)==0&&!mic_frames&&!mic_heard&&!mic_peak);
        assert(stop_io(0,OBJECT_CODEC,2)==0);assert_idle();
    } else if(!strcmp(argv[1],"parallel-read")){
        pthread_t a,b;assert(start_io(0,OBJECT_CODEC,1)==0);
        start_thread(&a,read_op);start_thread(&b,read_op);join(a);join(b);
        assert(mic_frames==6&&mic_heard==2&&mic_peak==1200);
        assert(stop_io(0,OBJECT_CODEC,1)==0);assert_idle();
    } else if(!strcmp(argv[1],"speaker") || !strcmp(argv[1],"speaker-fallback")){
        fail_speaker_rdwr=!strcmp(argv[1],"speaker-fallback");
        assert(initialize(0,0)==0 && sink>=10 && other_initializations==2 && volume_updates==1);
        unsigned before=opens;assert(before==(fail_speaker_rdwr?2u:1u));
        assert(start_io(0,OBJECT_SPEAKER,1)==0&&speaker_dev.running==1);
        assert(start_io(0,OBJECT_SPEAKER,2)==0&&speaker_dev.running==2);
        assert(stop_io(0,OBJECT_SPEAKER,1)==0&&speaker_dev.running==1);
        assert(stop_io(0,OBJECT_SPEAKER,2)==0&&!speaker_dev.running&&opens==before&&!closes&&!reads);
    } else if(!strcmp(argv[1],"speaker-failure")){
        fail_open=true;assert(initialize(0,0)==0&&sink<0&&opens==2&&other_initializations==2);
        assert(start_io(0,OBJECT_SPEAKER,1)!=0);
        assert(opens==4&&!speaker_dev.running&&!speaker_dev.seed&&!volume_updates);
        fail_open=false;assert(start_io(0,OBJECT_CODEC,1)==0&&codec_dev.running==1);
        assert(stop_io(0,OBJECT_CODEC,1)==0);assert_idle();
    } else if(!strcmp(argv[1],"speaker-recover")){
        fail_open=true;assert(initialize(0,0)==0&&sink<0&&opens==2);
        fail_open=false;assert(start_io(0,OBJECT_SPEAKER,1)==0&&sink>=10&&speaker_dev.running==1&&opens==3&&volume_updates==1&&last_route_sent==ANNIBALE_AUDIO_ROUTE_SPEAKER);
        int fd=sink;assert(start_io(0,OBJECT_SPEAKER,2)==0&&sink==fd&&opens==3);
        assert(stop_io(0,OBJECT_SPEAKER,1)==0&&stop_io(0,OBJECT_SPEAKER,2)==0);
        assert(!speaker_dev.running&&sink==fd&&closes==0);
    } else if(!strcmp(argv[1],"receiver-recover")){
        fail_open=true;assert(initialize(0,0)==0&&sink<0&&opens==2);
        fail_open=false;assert(start_io(0,OBJECT_RECEIVER,1)==0&&sink>=10&&receiver_dev.running==1&&opens==3&&route_updates==1&&last_route_sent==ANNIBALE_AUDIO_ROUTE_RECEIVER);
        assert(stop_io(0,OBJECT_RECEIVER,1)==0&&!receiver_dev.running&&closes==0);
    } else if(!strcmp(argv[1],"speaker-open-stop")){
        fail_open=true;assert(initialize(0,0)==0&&sink<0);fail_open=false;
        open_entered=false;hold_open=true;hold_speaker_only=true;
        pthread_t a,b;start_thread(&a,speaker_start_op);wait_flag(&start_attempted);
        /* Old StartIO may complete without even trying to reopen. */
        if(completed_during_hold(&start_finished)) {join(a);assert(0);}
        wait_flag(&open_entered);
        start_thread(&b,speaker_stop_op);wait_flag(&stop_attempted);
        bool early=completed_during_hold(&stop_finished);
        /* Ordinary microphone operation uses its own transition lock. */
        assert(start_io(0,OBJECT_CODEC,1)==0&&codec_dev.running==1);
        assert(stop_io(0,OBJECT_CODEC,1)==0);
        release(&release_open);join(a);join(b);
        assert(!early&&start_status==0&&stop_status==0&&!speaker_dev.running&&sink>=10&&volume_updates==1);
    } else return 2;
    puts("ordinary mock-fd lifecycle");return 0;
}
'''
if __name__=="__main__":
    assert len(sys.argv)==2, "supply isolated userland source root"
    main(sys.argv[1])
