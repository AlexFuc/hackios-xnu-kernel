"""Ordinary CoreVideo buffer/render outcomes, actual applied source fragments.

All buffer, render and delivery functions are synthetic. No media capture,
Apple private component, or hardware I/O is involved.
"""
from pathlib import Path
import os,re,shutil,subprocess,sys,tempfile

def main(root_path):
    source=(Path(root_path)/"userland/src/services/camera_device_stream.inc").read_text("utf8")
    def fn(name,optional=False):
        m=re.search(r'static (?:void|bool)(?: __attribute__\(\(unused\)\))?\s+'+name+r'\([^;]*?\)\s*\{',source)
        if optional and not m:return ""
        assert m,name
        e,d=m.end(),1
        while d:
            d+=(source[e]=="{")-(source[e]=="}");e+=1
        return source[m.start():e]
    job=re.search(r'struct render_job\s*\{.*?\n\};',source,re.S).group()
    render=fn("render_layout_ok",True)+"\n"+fn("render_rejected",True)+"\n"+fn("render_picture")
    preview=fn("deliver_unlocked")
    preview=preview[preview.index("\tif (timing != NULL) timing->render_begin"):preview.index("\tif (run_face_detect)")]
    legacy=fn("deliver")
    legacy=legacy[legacy.index("\tif (timing != NULL) {\n\t\ttiming->render_begin"):legacy.index("\tbool vr =",legacy.index("render_picture("))]
    still=fn("still_run")
    still=still[still.index("\tstill_release_zsl(j);"):]
    code=fixture.replace("STRUCT\n",job+"\n").replace("RENDER\n",render+"\n").replace("PREVIEW\n",preview+"\n").replace("LEGACY\n",legacy+"\n").replace("STILL\n",still+"\n")
    cc=os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
    cases=("bgra-normal","nv12-normal","x422-normal","preview-lock-fail","legacy-lock-fail","still-lock-fail",
           "preview-unlock-fail","still-unlock-fail","bgra-missing","bgra-stride","nv12-missing",
           "nv12-stride","x422-rows","odd-dimensions","unsupported-width","still-normal","still-queued")
    fails=[]
    with tempfile.TemporaryDirectory(prefix="waffle-camera-buffers-") as tmp:
        p=Path(tmp);c=p/"fixture.c";exe=p/"fixture.exe";c.write_text(code,encoding="utf8")
        subprocess.run([cc,"-std=gnu11","-Wall","-Wextra","-Werror","-O2",str(c),"-pthread","-o",str(exe)],check=True)
        for case in cases:
            proc=subprocess.run([str(exe),case],capture_output=True,text=True,timeout=10)
            print(("PASS " if proc.returncode==0 else "FAIL ")+case)
            if proc.returncode:fails.append(case)
    assert not fails,fails
    print("PASS: ordinary camera buffer lock, render and ownership")
fixture=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#define PF_BGRA 1
#define PF_420F 2
#define PF_420V 3
#define PF_X420 4
#define PF_X422 5
#define PF_XF20 6
#define CAM_STREAM_ACTIVE 1
#define kCVReturnSuccess 0
#define kCVAttachmentMode_ShouldPropagate 0
#define QOS_CLASS_UTILITY 0
#define QOS_CLASS_USER_INTERACTIVE 1
struct output {const char *name;};
struct isp {double drc;int color_space;};
struct annibale_camera_frame {uint32_t width,height,exposure_lines,gain_unity,gain;uint64_t sequence;};
struct preview_timing {uint64_t render_begin,render_end;};
struct shot_env {int dummy;};
typedef struct buffer {size_t planes,yw,yh,uw,uh,ys,us,packed_stride;bool y_missing,uv_missing,bg_missing,lock_fail,unlock_fail;uint8_t y[8192],uv[8192],packed[8192];} *CVPixelBufferRef;
static struct buffer storage;
typedef struct {unsigned numer,denom;} mach_timebase_info_data_t;
struct stream {int state;uint64_t capture_epoch;void *still_deliver_queue;pthread_mutex_t lock;};
struct still_job {struct stream *s;struct output *out;CVPixelBufferRef pb;uint32_t pf,width,height;struct isp isp;uint64_t capture_epoch,enqueued;int slot_idx;void *metadata;struct shot_env env;};
static unsigned locks,unlocks,dispatches,releases,submits,metadata_calls,zsl_releases,slot_releases,still_frees,queued,expands;
static bool locked;
static int CVPixelBufferLockBaseAddress(CVPixelBufferRef p,int a){(void)a;locks++;if(p->lock_fail)return 1;assert(!locked);locked=true;return 0;}
static int CVPixelBufferUnlockBaseAddress(CVPixelBufferRef p,int a){(void)a;unlocks++;if(!locked)return 1;locked=false;return p->unlock_fail;}
static uint8_t *CVPixelBufferGetBaseAddress(CVPixelBufferRef p) __attribute__((unused));
static uint8_t *CVPixelBufferGetBaseAddress(CVPixelBufferRef p){return p->bg_missing?NULL:p->packed;}
static size_t CVPixelBufferGetBytesPerRow(CVPixelBufferRef p) __attribute__((unused));
static size_t CVPixelBufferGetBytesPerRow(CVPixelBufferRef p){return p->packed_stride;}
static size_t CVPixelBufferGetPlaneCount(CVPixelBufferRef p) __attribute__((unused));
static size_t CVPixelBufferGetPlaneCount(CVPixelBufferRef p){return p->planes;}
static uint8_t *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef p,int plane){return plane?(p->uv_missing?NULL:p->uv):(p->y_missing?NULL:p->y);}
static size_t CVPixelBufferGetWidthOfPlane(CVPixelBufferRef p,int plane){return plane?p->uw:p->yw;}
static size_t CVPixelBufferGetHeightOfPlane(CVPixelBufferRef p,int plane){return plane?p->uh:p->yh;}
static size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef p,int plane){return plane?p->us:p->ys;}
static bool rigging_switch_on(const char *a,const char *b){(void)a;(void)b;return false;}
static uint32_t still_render_pieces(void){return 2;}
static uint64_t mach_absolute_time(void){return 100;}
static void mach_timebase_info(mach_timebase_info_data_t *t){t->numer=t->denom=1;}
static int dispatch_get_global_queue(int q,int n){(void)q;(void)n;return 0;}
static void dispatch_apply_f(size_t n,int q,void *ctx,void (*fn)(void*,size_t)){assert(n>0);(void)q;(void)ctx;(void)fn;dispatches++;}
static void *camera_preview_active_pool __attribute__((unused))=NULL;
static void camera_preview_pool_apply(void *p,size_t n,void *ctx,void (*fn)(void*,size_t)) __attribute__((unused));
static void camera_preview_pool_apply(void *p,size_t n,void *ctx,void (*fn)(void*,size_t)){(void)p;dispatch_apply_f(n,0,ctx,fn);}
static void render_piece(void *ctx,size_t i){(void)ctx;(void)i;}
static void isp_still_ltm_y(const struct isp *a,const struct annibale_camera_frame *b,uint8_t *c,size_t d,uint32_t e,uint32_t f,bool g,bool h){(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;(void)h;}
static void isp_still_usm_y(const struct isp *a,const struct annibale_camera_frame *b,uint8_t *c,size_t d,uint32_t e,uint32_t f,bool g){(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;}
static void isp_expand_10bit_plane(uint8_t *a,size_t b,uint32_t c,uint32_t d,bool e){(void)a;(void)b;(void)c;(void)d;(void)e;expands++;}
static void say(const char *f,...){(void)f;}
static void CVPixelBufferRelease(CVPixelBufferRef p){assert(p==&storage);releases++;}
static void *colour_attachments(int c,bool r){(void)c;(void)r;return NULL;}
static void CVBufferSetAttachments(CVPixelBufferRef p,void *a,int b){(void)p;(void)a;(void)b;metadata_calls++;}
static void attach_frame_intrinsics(CVPixelBufferRef p,struct stream *s,const struct isp *i,const struct annibale_camera_frame *f){(void)p;(void)s;(void)i;(void)f;metadata_calls++;}
static void attach_metadata(struct stream *s,struct output *o,CVPixelBufferRef p,void *m,const struct isp *i,const struct shot_env *e){(void)s;(void)o;(void)p;(void)m;(void)i;(void)e;metadata_calls++;}
static void still_release_zsl(struct still_job *j){(void)j;zsl_releases++;}
static void still_release_slot(struct stream *s,int *slot){(void)s;assert(*slot>=0);slot_releases++;*slot=-1;}
static void still_free(struct still_job *j){assert(j->slot_idx==-1);still_frees++;CVPixelBufferRelease(j->pb);}
static void still_deliver(void *p){submits++;still_free(p);}
static void dispatch_async_f(void *q,void *p,void(*fn)(void*)){assert(q);queued++;fn(p);}
STRUCT
RENDER
static void preview_path(struct output *out,CVPixelBufferRef pb,uint32_t pf,uint32_t width,uint32_t height,const struct isp *isp,const struct annibale_camera_frame *f,const uint8_t *raw){
    struct preview_timing t={0},*timing=&t;
PREVIEW
    submits++;
}
static void legacy_path(struct output *out,CVPixelBufferRef pb,uint32_t pf,uint32_t width,uint32_t height,const struct isp *isp,const struct annibale_camera_frame *f,const uint8_t *raw){
    struct preview_timing t={0},*timing=&t;bool is_still=false;
LEGACY
    submits++;
}
static void still_path(struct still_job *j,const struct annibale_camera_frame *f,const uint8_t *raw){
    struct stream *s=j->s;
    mach_timebase_info_data_t tb={1,1};
    bool live=true,hdr_merged=false;
STILL
static void init_buffer(uint32_t pf){
    memset(&storage,0,sizeof(storage));storage.planes=2;storage.yw=16;storage.yh=16;storage.uw=8;storage.uh=(pf==PF_X422?16:8);
    storage.ys=64;storage.us=64;storage.packed_stride=64;
}
int main(int argc,char **argv){
    assert(argc==2);uint32_t pf=PF_420F,width=16,height=16;
    bool fail=false,prelock=false,lock_failure=false,will_dispatch=true,is_still=false,is_legacy=false;
    if(strstr(argv[1],"bgra"))pf=PF_BGRA;
    if(strstr(argv[1],"x422"))pf=PF_X422;
    if(strstr(argv[1],"still"))is_still=true;
    if(strstr(argv[1],"legacy"))is_legacy=true;
    init_buffer(pf);
    if(strstr(argv[1],"lock-fail") && !strstr(argv[1],"unlock-fail")) {storage.lock_fail=true;fail=true;lock_failure=true;will_dispatch=false;}
    if(strstr(argv[1],"unlock-fail")) {storage.unlock_fail=true;fail=true;}
    if(!strcmp(argv[1],"bgra-missing")) {storage.bg_missing=true;fail=true;will_dispatch=false;}
    if(!strcmp(argv[1],"bgra-stride")) {storage.packed_stride=16;fail=true;will_dispatch=false;}
    if(!strcmp(argv[1],"nv12-missing")) {storage.uv_missing=true;fail=true;will_dispatch=false;}
    if(!strcmp(argv[1],"nv12-stride")) {storage.us=8;fail=true;will_dispatch=false;}
    if(!strcmp(argv[1],"x422-rows")) {storage.uh=8;fail=true;will_dispatch=false;}
    if(!strcmp(argv[1],"odd-dimensions")) {height=15;fail=true;will_dispatch=false;}
    if(!strcmp(argv[1],"unsupported-width")) {width=8193;fail=prelock=true;will_dispatch=false;}
    struct output out={"test"};
    struct isp isp={1.0,0};
    struct annibale_camera_frame f={16,16,1,256,256,1};
    uint8_t raw[512]={0};
    if(is_still){
        struct stream s={.state=CAM_STREAM_ACTIVE,.capture_epoch=1,.lock=PTHREAD_MUTEX_INITIALIZER};
        if(!strcmp(argv[1],"still-queued"))s.still_deliver_queue=&s;
        struct still_job j={.s=&s,.out=&out,.pb=&storage,.pf=pf,.width=width,.height=height,.isp=isp,.capture_epoch=1,.slot_idx=0};
        still_path(&j,&f,raw);
        assert(zsl_releases==1&&slot_releases==1&&still_frees==1&&releases==1);
        assert(metadata_calls==(fail?0u:3u));
        assert(queued==(unsigned)(!strcmp(argv[1],"still-queued")&&!fail));
    } else if(is_legacy) legacy_path(&out,&storage,pf,width,height,&isp,&f,raw);
    else preview_path(&out,&storage,pf,width,height,&isp,&f,raw);
    assert(locks==(prelock?0u:1u)&&unlocks==(prelock||lock_failure?0u:1u));
    assert(!locked&&dispatches==(unsigned)will_dispatch&&submits==(unsigned)!fail);
    if(!is_still)assert(releases==(unsigned)fail);
    assert(expands==(will_dispatch && pf==PF_X422?2u:0u));
    puts("ordinary pixel-buffer outcome");return 0;
}
'''
if __name__=="__main__":
    assert len(sys.argv)==2
    main(sys.argv[1])
