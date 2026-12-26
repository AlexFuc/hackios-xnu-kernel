/* Host-only doubles for CoreFoundation/dispatch; FUNCTIONS below are extracted
 * verbatim from the pinned, patched camera bridge and ISP by test_camera_capture.py. */
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* FRAME */
typedef const void *CFTypeRef, *CFDictionaryRef, *CFNumberRef, *CVPixelBufferPoolRef;
typedef const char *CFStringRef;
typedef struct object *CFMutableDictionaryRef;
typedef int OSStatus;
typedef void (*pixel_buffer_handler)(int, uint64_t);
struct object { int kind, number, count; const char *keys[4]; const void *vals[4]; };
enum { DICT=1, POOL, NUMBER, ERR_PARAM=-50, OUTPUTS=3, CAM_STREAM_ACTIVE=2, ZSL_RING_SLOTS=4 };
#define CFSTR(k) k
#define CFDictionaryGetTypeID() DICT
#define CVPixelBufferPoolGetTypeID() POOL
#define CFStringGetTypeID() 99
#define CFNumberGetTypeID() NUMBER
#define kCFNumberSInt64Type 4
#define kCVPixelBufferPixelFormatTypeKey "PoolPF"
#define kCVPixelBufferWidthKey "PoolWidth"
#define kCVPixelBufferHeightKey "PoolHeight"
static struct object null_obj;
#define kCFNull (&null_obj)
static const char primary[]="Primary", still[]="Still", unknown[]="Other";
static int CFGetTypeID(const void *o) {
    if (o==primary || o==still || o==unknown) return CFStringGetTypeID();
    return ((const struct object *)o)->kind;
}
static int CFDictionaryGetCount(const struct object *o) { return o->count; }
static const void *CFDictionaryGetValue(const struct object *o,const char *k) {
    for(int i=0;i<o->count;i++) if(!strcmp(o->keys[i],k)) return o->vals[i];
    return NULL;
}
static void CFDictionaryRemoveValue(struct object *o,const char *k) {
    for(int i=0;i<o->count;i++)if(!strcmp(o->keys[i],k)){ int j=--o->count;o->keys[i]=o->keys[j];o->vals[i]=o->vals[j];return; }
}
static void CFDictionaryApplyFunction(const struct object *o,void(*fn)(const void*,const void*,void*),void *ctx) {
    for(int i=0;i<o->count;i++) fn(o->keys[i],o->vals[i],ctx);
}
static bool CFNumberGetValue(const struct object *o,int type,int64_t *n) { (void)type; *n=o->number;return true; }
static CFDictionaryRef CVPixelBufferPoolGetPixelBufferAttributes(const struct object *o){return o->vals[0];}
static int output_index(const void *p){return p==primary?0:p==still?1:-1;}
static int refsA,refsB;
static void *block_copy(const void *p){++*(int*)p;return (void*)p;}
#define Block_copy(p) block_copy(p)
#define Block_release(p) ((void)--*(int*)(p))
#define pthread_mutex_lock(m) ((void)(m))
#define pthread_mutex_unlock(m) ((void)(m))
typedef struct {unsigned numer,denom;} mach_timebase_info_data_t;
static void mach_timebase_info(mach_timebase_info_data_t *t){t->numer=t->denom=1;}
#define CMClockMakeHostTimeFromSystemUnits(t) (t)
#define mach_absolute_time() UINT64_C(12340)
#define PF_420V 1
#define PF_X422 2
#define PF_X420 3
#define kCVAttachmentMode_ShouldPropagate 1
static void say(const char *fmt,...) {(void)fmt;}
struct output {char *name;void *handler; unsigned delivered;};
struct zsl_frame {uint8_t *buf;uint32_t bytes;float sharpness;bool valid;uint32_t readers;uint64_t epoch;};
struct isp {float zoom;int color_space;bool turned;};
struct stream {int lock,state;uint64_t capture_epoch,stills_given;struct output out[OUTPUTS];struct zsl_frame zsl_ring[4],still_pool[1];void *still_queue,*still_deliver_queue;};
struct still_job {struct stream *s;struct output *out;int slot_idx,zsl_count,zsl_base_idx,zsl_slots[4];
    void *handler;uint64_t capture_epoch,pts,enqueued;uint32_t frame_bytes,width,height,pf;struct isp isp;int pb,metadata,env;};
static bool rendered_merge;static int delivered,freed;
static uint64_t rendered_source,delivered_pts;
static void capture_render(const struct annibale_camera_frame *f,bool merged){rendered_source=f->time;rendered_merge=merged;}
#define render_picture(out,pb,pf,width,height,isp,f,raw,still,merged) ((void)(raw),capture_render(f,merged),true)
#define CVBufferSetAttachments(pb,att,mode) ((void)(att))
#define colour_attachments(cs,vr) ((void)(vr))
#define attach_frame_intrinsics(pb,s,isp,f) ((void)(f))
#define attach_metadata(s,out,pb,md,isp,env) ((void)(env))
static void still_release_zsl(struct still_job *j){(void)j;}
static void still_release_slot(struct stream *s,int *slot){(void)s; (void)slot;}
static void still_free(struct still_job *j){(void)j;freed++;}
static void on_shot(int pb,uint64_t pts){(void)pb;delivered_pts=pts;delivered++;}
static void *delayed_queue, *pending_arg;
static void (*pending_fn)(void *);

static void dispatch_async_f(void *q,void *arg,void(*fn)(void*)){assert(q);if(q==delayed_queue){pending_fn=fn;pending_arg=arg;}else fn(arg);}

/* Depend only on whether the full/fast raster was selected and which rows it wrote. */
struct pipe { int unused; };
static int fail_alloc, fast_calls;
static void *test_alloc(size_t n) { return fail_alloc ? NULL : malloc(n); }
static void isp_render_nv12(const struct isp *i,const struct annibale_camera_frame *f,const uint8_t *raw,
    uint8_t *y,size_t yp,uint8_t *uv,size_t cp,uint32_t w,uint32_t h,uint32_t a,uint32_t b,bool vr) {
    (void)i;(void)f;(void)raw;(void)vr;++fast_calls;
    for(uint32_t r=a;r<b&&r<h;r++){memset(y+r*yp,17,w);if(!(r%2))memset(uv+(r/2)*cp,128,w);}
}
static void cfa(uint32_t b,int c[4]) { (void)b;c[0]=0; }
static void pipe_init(const struct isp *i,struct pipe *p,uint32_t black){(void)i;(void)black;p->unused=0;}
static void unpack_line(const struct annibale_camera_frame *f,const uint8_t *raw,int row,int *p){(void)f;(void)raw;(void)row;p[0]=0;}
static void full_line(const struct isp *i,const struct annibale_camera_frame *f,const int *const *l,uint32_t r,
    const int *c,const struct pipe *p,uint8_t *o){(void)i;(void)l;(void)r;(void)c;(void)p;memset(o,72,3*f->width);}
static void demosaic_row(const struct isp *i,const struct annibale_camera_frame *f,const uint8_t *raw,
    uint32_t r,const int *c,const struct pipe *p,int *const l[5],uint8_t *o){
    (void)raw;full_line(i,f,(const int *const *)l,r,c,p,o);}
static void nv12_pair(const uint8_t *a,const uint8_t *b,uint32_t w,uint8_t *y,uint8_t *z,uint8_t *uv,bool vr,bool bt){
    (void)vr;(void)bt;for(uint32_t x=0;x<w;x++){y[x]=a[3*x];if(z)z[x]=b[3*x];uv[x]=128;}}
static void smooth_uv_row(uint8_t *u,uint32_t w){(void)u;(void)w;}

/* FUNCTIONS */

static void handlers_test(void){
    struct stream s={0};struct object e={.kind=DICT},a={.kind=DICT,.count=1,.keys={"PixelBufferHandler"},.vals={&refsA}},
      b={.kind=DICT,.count=1,.keys={"PixelBufferHandler"},.vals={&refsB}},
      d={.kind=DICT,.count=1,.keys={still},.vals={&a}},bad={.kind=NUMBER};
    assert(!set_output_handlers(&s,&d) && s.out[1].handler==&refsA);
    d.keys[0]=primary;d.vals[0]=&b;
    assert(!set_output_handlers(&s,&d) && refsB==1 && refsA==1);
    assert(set_output_handlers(&s,&bad)==ERR_PARAM && refsA==1 && refsB==1);
    d.keys[0]=unknown;d.vals[0]=kCFNull;
    assert(!set_output_handlers(&s,&d) && refsA==1 && refsB==1);
    d.keys[0]=still;d.vals[0]=&e;
    assert(!set_output_handlers(&s,&d) && refsA==0 && refsB==1);
    assert(!set_output_handlers(&s,&e) && !refsB);
    d.vals[0]=&a;assert(!set_output_handlers(&s,&d));assert(!set_output_handlers(&s,NULL) && !refsA);
    struct object f={.kind=NUMBER,.number=142},g={.kind=NUMBER,.number=82};
    struct object attrs={.kind=DICT,.count=1,.keys={"PoolPF"},.vals={&f}},pool={.kind=POOL,.vals={&attrs}};
    struct object cfg={.kind=DICT,.count=2,.keys={"PixelFormat","BufferPool"},.vals={&g,&pool}};
    assert(output_pixel_format(&cfg)==142);cfg.count=1;assert(output_pixel_format(&cfg)==82);
    cfg.count=2;struct object patch={.kind=DICT,.count=1,.keys={"PixelFormatType"},.vals={&f}};
    discard_stale_pool(&cfg,&patch);assert(!CFDictionaryGetValue(&cfg,"PixelFormat")&&output_pixel_format(&cfg)==142);
    patch.vals[0]=&g;discard_stale_pool(&cfg,&patch);assert(!CFDictionaryGetValue(&cfg,"BufferPool"));
    struct object size={.kind=NUMBER,.number=32},otherSize={.kind=NUMBER,.number=16};
    attrs.count=2;attrs.keys[1]="PoolWidth";attrs.vals[1]=&size;
    cfg=(struct object){.kind=DICT,.count=1,.keys={"BufferPool"},.vals={&pool}};
    patch.keys[0]="Width";patch.vals[0]=&size;discard_stale_pool(&cfg,&patch);assert(output_pixel_format(&cfg)==142);
    patch.vals[0]=&otherSize;discard_stale_pool(&cfg,&patch);assert(!CFDictionaryGetValue(&cfg,"BufferPool"));
    assert(output_pixel_format(NULL)==0 && output_pixel_format(&e)==0);
}
struct image {struct annibale_camera_frame f;uint8_t bytes[84*64];};
static void hdr_test(void){
    struct image shutter={.f={.width=64,.height=64,.stride=84,.header_bytes=sizeof(shutter.f),
        .format=1,.bayer=0,.gain_unity=256,.gain=256,.exposure_lines=300,.sequence=5,.time=500}},
      base=shutter,alt=shutter,pool=shutter; base.f.sequence=4;base.f.time=400;
    for(unsigned y=0;y<64;y++) for(unsigned x=0;x<64;x+=4){
        uint8_t *b=base.bytes+y*84+x/4*5;
        /* Constant green = ambiguous alignment. Non-green channels contain fine detail. */
        unsigned d=310+(x*7+y*5)%17;
        raw10_pack4(b, y%2?300:d, y%2?d:300,y%2?300:d+7,y%2?d+7:300);
    }
    memcpy(alt.bytes,base.bytes,sizeof(base.bytes));const uint8_t *alts[]={alt.bytes};memset(pool.bytes,0xA5,sizeof(pool.bytes));
    assert(isp_hdr_merge_raw10(&base.f,base.bytes,alts,1,pool.bytes));
    for(int y=0;y<64;y++){assert(!memcmp(pool.bytes+y*84,base.bytes+y*84,80));assert(pool.bytes[y*84+80]==0xA5);}
    memset(alt.bytes,0xff,sizeof(alt.bytes));assert(isp_hdr_merge_raw10(&base.f,base.bytes,alts,1,pool.bytes));
    for(int y=0;y<64;y++){assert(!memcmp(pool.bytes+y*84,base.bytes+y*84,80));assert(pool.bytes[y*84+80]==0xA5);}
    struct stream s={.state=CAM_STREAM_ACTIVE,.still_queue=&pool,.still_deliver_queue=&pool};
    s.still_pool[0].buf=(uint8_t*)&pool;
    s.zsl_ring[0]=(struct zsl_frame){.buf=(uint8_t*)&base,.bytes=sizeof(base),.valid=true};
    s.zsl_ring[1]=(struct zsl_frame){.buf=(uint8_t*)&alt,.bytes=sizeof(alt),.valid=true};
    assert(zsl_matches(&s.zsl_ring[0],&shutter.f,sizeof(shutter)));
    base.f.sequence=1;assert(!zsl_matches(&s.zsl_ring[0],&shutter.f,sizeof(shutter)));
    base.f.sequence=4;base.f.width=32;assert(!zsl_matches(&s.zsl_ring[0],&shutter.f,sizeof(shutter)));
    base.f.width=64;base.f.gain=UINT32_MAX;assert(!zsl_matches(&s.zsl_ring[0],&shutter.f,sizeof(shutter)));base.f.gain=256;
    base.f.focus=40;shutter.f.focus=41;assert(!zsl_matches(&s.zsl_ring[0],&shutter.f,sizeof(shutter)));
    shutter.f.focus=base.f.focus=alt.f.focus=0;
    struct still_job j={.handler=(void*)on_shot,.s=&s,.out=&s.out[0],.frame_bytes=sizeof(shutter),.zsl_slots={0,1},.zsl_count=2,.zsl_base_idx=0};
    still_dispatch(&s,&j,(const uint8_t*)&shutter);
    assert(delivered==1 && rendered_merge && rendered_source==400 && delivered_pts==500);
    j.zsl_count=0;still_dispatch(&s,&j,(const uint8_t*)&shutter);
    assert(delivered==2 && !rendered_merge && rendered_source==500 && delivered_pts==500);
    s.state=0;still_dispatch(&s,&j,(const uint8_t*)&shutter);assert(delivered==2 && freed==3);
    /* The old shutter can also be sitting in the delivery queue when a new graph opens. */
    s.state=CAM_STREAM_ACTIVE; s.still_queue=&s;delayed_queue=s.still_deliver_queue;
    still_dispatch(&s,&j,(const uint8_t*)&shutter);assert(pending_fn && delivered==2);
    ++s.capture_epoch;pending_fn(pending_arg);assert(delivered==2 && freed==4);
    still_dispatch(&s,&j,(const uint8_t*)&shutter);assert(delivered==2 && freed==5);

}
static void optics_test(void){
    struct isp i={.zoom=1};struct annibale_camera_frame f={.width=4096,.height=3072};float a[12];
    assert(isp_frame_intrinsics(&i,&f,1920,1080,90,a));assert(fabs(a[0]-960)<.01&&fabs(a[5]-960)<.01);
    assert(isp_frame_intrinsics(&i,&f,1200,1200,90,a));assert(fabs(a[0]-800)<.01&&fabs(a[5]-800)<.01);
    i.zoom=2;assert(isp_frame_intrinsics(&i,&f,1200,1200,90,a));assert(fabs(a[0]-1600)<.01);
    assert(a[8]==600&&a[9]==600&&a[10]==1);assert(!isp_frame_intrinsics(&i,&f,0,1200,90,a));
    assert(!isp_frame_intrinsics(&i,&f,1200,1200,NAN,a));
}
static void raster_test(void){
    struct annibale_camera_frame f={.width=16,.height=8};struct isp i={.zoom=1};
    uint8_t raw[160]={0}, y[8*20], uv[4*20]; int expected=0;
    for(int j=0;j<4;j++){fail_alloc=!(j%2);memset(y,0xCC,sizeof(y));memset(uv,0xCC,sizeof(uv));
        if(j<2)isp_render_full_nv12(&i,&f,raw,y,20,uv,20,2,4,false);
        else isp_render_still_nv12(&i,&f,raw,y,20,uv,20,16,8,2,4,true);
        expected+=!!fail_alloc;assert(fast_calls==expected);
        for(unsigned r=0;r<8;r++)for(unsigned x=0;x<20;x++)
            assert(y[20*r+x]==(r>=2&&r<4&&x<16?(fail_alloc?17:72):0xCC));
        for(unsigned r=0;r<4;r++)for(unsigned x=0;x<20;x++)
            assert(uv[20*r+x]==(r==1&&x<16?128:0xCC));
    }
}
int main(void){handlers_test();hdr_test();optics_test();raster_test();return 0;}
