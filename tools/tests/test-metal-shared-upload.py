#!/usr/bin/env python3
"""Host fixture: execute production shared-backing query, dirty tracker and CPU upload block.

Uses a minimal Objective-C runtime double, not Metal or a GPU. A queued writer
updates the same backing only when the mock same-device Mesa finish runs.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

DRIVER=Path(__file__).resolve().parents[1]/"userland-driver"

def block(source,marker):
    at=source.index(marker);begin=source.index("{",at);depth=0
    for i in range(begin,len(source)):
        if source[i]=="{":depth+=1
        elif source[i]=="}":
            depth-=1
            if depth==0:return source[at:i+1]
    raise ValueError("unclosed source block "+marker)

PREFIX=r"""
#include <objc/objc.h>
#include <objc/runtime.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do{if(!(x)){fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x);exit(1);}}while(0)
typedef unsigned os_unfair_lock;
#define OS_UNFAIR_LOCK_INIT 0u
static void os_unfair_lock_lock(os_unfair_lock *l){CHECK(!*l);*l=1;}
static void os_unfair_lock_unlock(os_unfair_lock *l){CHECK(*l);*l=0;}
static char events[32];static unsigned at,alive;
static void event(char c){CHECK(at+1<sizeof(events));events[at++]=c;events[at]=0;}
struct rwa_device { uint32_t *pending;uint32_t value;bool fail; };
struct rwa_buffer { unsigned dummy; };
struct rwa_texture { uint32_t captured; };
__attribute__((objc_root_class))
@interface FixtureObject {
@public Class isa;
    unsigned refs;
}
+ (id)make;
+ (Class)class;
- (id)retain;
- (void)release;
- (void)dispose;
- (BOOL)isKindOfClass:(Class)c;
@end
@implementation FixtureObject
+ (id)make {
    FixtureObject *o=class_createInstance(self,0);
    CHECK(o);o->refs=1;alive++;return o;
}
+ (Class)class {return self;}
- (id)retain {CHECK(refs);refs++;return self;}
- (void)release {CHECK(refs);if(!--refs){[self dispose];}}
- (void)dispose {CHECK(alive);alive--;object_dispose(self);}
- (BOOL)isKindOfClass:(Class)c {
    for(Class k=object_getClass(self);k;k=class_getSuperclass(k))if(k==c)return YES;
    return NO;
}
@end
@interface FixtureDevice : FixtureObject {@public struct rwa_device dev;}
- (struct rwa_device *)mesaDevice;
@end
@implementation FixtureDevice
- (struct rwa_device *)mesaDevice{return &dev;}
@end
@interface AnnibaleMetalBuffer : FixtureObject {
@public
    struct rwa_buffer *_mesa;
    struct rwa_buffer storage;
    void *_contents;
    void *_callerBytes;
    void *_iosurface;
    FixtureDevice *_owner;
}
- (struct rwa_buffer *)mesaBuffer;
- (BOOL)annibaleHasSharedBacking;
- (FixtureDevice *)device;
- (void *)contents;
@end
@implementation AnnibaleMetalBuffer
- (struct rwa_buffer *)mesaBuffer {return _mesa;}
- (FixtureDevice *)device {return _owner;}
- (void *)contents {event('R');return _contents;}
"""
SUFFIX=r"""
@end
@interface FixtureTexture : FixtureObject {
@public FixtureDevice *owner;struct rwa_texture texture;
}
- (FixtureDevice *)device;
- (struct rwa_texture *)mesaTexture;
@end
@implementation FixtureTexture
- (FixtureDevice *)device{return owner;}
- (struct rwa_texture *)mesaTexture{return &texture;}
@end
enum { RW_COPY_BUFFER_TEXTURE=4 };
@interface AnnibaleMetalWork : FixtureObject {
@public unsigned copyKind;
    id buffers[2],textures[2];
    size_t copyOffsets[2],copyLength;
    unsigned copyLevels[2],copySlices[2],copyOrigins[2][3],copySize[3];
}
- (void)dispose;
@end
@implementation AnnibaleMetalWork
- (void)dispose {
    [buffers[0] release];[textures[0] release];[super dispose];
}
@end
typedef int (*rw_buffer_to_texture_nowait_fn_t)(struct rwa_buffer *,size_t,size_t,
    struct rwa_texture *,unsigned,unsigned,const unsigned[3],const unsigned[3],char *,size_t);
static struct {
    int (*finish)(struct rwa_device *,char *,size_t);
    int (*texture_write)(struct rwa_texture *,unsigned,unsigned,const unsigned[3],
                        const unsigned[3],const void *,size_t,char *,size_t);
} mesa;
static unsigned rw_compute_ever_created,rw_argbuf_ever_created;
static bool force_finish,sync_draws,nowait;
static bool rw_sync_draws(void){return sync_draws;}
static bool rw_blit_force_finish(void){return force_finish;}
static int finish_mock(struct rwa_device *d,char *why,size_t n) {
    event('F');CHECK(d);
    if(d->fail){snprintf(why,n,"fixture GPU incomplete");return -1;}
    if(d->pending){*d->pending=d->value;d->pending=NULL;}
    return 0;
}
static int write_mock(struct rwa_texture *t,unsigned lev,unsigned slice,const unsigned origin[3],
                      const unsigned size[3],const void *bytes,size_t pitch,char *why,size_t n) {
    (void)lev;(void)slice;(void)origin;(void)size;(void)why;(void)n;
    CHECK(t && bytes && pitch==4);event('T');memcpy(&t->captured,bytes,4);return 0;
}
static int nowait_mock(struct rwa_buffer *b,size_t off,size_t pitch,struct rwa_texture *t,
                       unsigned lev,unsigned slice,const unsigned origin[3],const unsigned size[3],char *why,size_t n) {
    CHECK(b && t && off==0 && pitch==4);(void)lev;(void)slice;(void)origin;(void)size;(void)why;(void)n;
    event('G');return 0;
}
static rw_buffer_to_texture_nowait_fn_t rw_buffer_to_texture_nowait_sym(void) {
    return nowait?nowait_mock:NULL;
}
"""
HARNESS=r"""
static char why[256];
static void reset(void) {
    CHECK(!alive);
    rw_buf_gpu_dirty_clear();
    memset(rw_buf_render_dirty_set,0,sizeof(rw_buf_render_dirty_set));
    rw_buf_render_dirty_count=0;rw_buf_render_dirty_overflow=false;
    rw_compute_ever_created=rw_argbuf_ever_created=0;
    force_finish=sync_draws=nowait=false;
    mesa.finish=finish_mock;mesa.texture_write=write_mock;
    memset(why,0,sizeof(why));at=0;events[0]=0;
}
static AnnibaleMetalBuffer *buf(FixtureDevice *d,uint32_t *p,void *caller,void *surface) {
    AnnibaleMetalBuffer *b=[AnnibaleMetalBuffer make];
    b->_owner=d;b->_mesa=&b->storage;b->_contents=p;b->_callerBytes=caller;b->_iosurface=surface;
    return b;
}
static AnnibaleMetalWork *work(AnnibaleMetalBuffer *b,FixtureDevice *d) {
    AnnibaleMetalWork *w=[AnnibaleMetalWork make];FixtureTexture *t=[FixtureTexture make];
    t->owner=d;w->copyKind=RW_COPY_BUFFER_TEXTURE;w->copyLength=4;
    w->buffers[0]=[b retain];w->textures[0]=t;return w;
}
static uint32_t captured(AnnibaleMetalWork *w){return ((FixtureTexture *)w->textures[0])->texture.captured;}
static void alias(bool iosurface) {
    reset();FixtureDevice *d=[FixtureDevice make];uint32_t pixels=0x11;
    AnnibaleMetalBuffer *writer=buf(d,&pixels,iosurface?NULL:&pixels,iosurface?&pixels:NULL);
    AnnibaleMetalBuffer *reader=buf(d,&pixels,iosurface?NULL:&pixels,iosurface?&pixels:NULL);
    CHECK(writer!=reader && reader->_contents==writer->_contents);
    CHECK([reader annibaleHasSharedBacking]);
    rw_buf_mark_render_dirty(writer);
    rw_buf_mark_gpu_dirty((id)(uintptr_t)0x1230);
    CHECK(!rw_buf_is_gpu_dirty(reader));
    d->dev.pending=&pixels;d->dev.value=0x27;
    AnnibaleMetalWork *w=work(reader,d);[reader release];CHECK(alive==5);
    CHECK(actual_upload(w,why,sizeof(why))==0);
    if(captured(w)!=0x27 || strcmp(events,"FRT")!=0) {
        fprintf(stderr,"alias upload got %#x, expected completed %#x, events %s (finish before CPU read required)\n",captured(w),0x27,events);exit(1);
    }
    CHECK(rw_buf_is_gpu_dirty((id)(uintptr_t)0x1230)); /* new shared-only finish must not globally clear */
    [w release];[writer release];[d release];CHECK(!alive);
}
static void ordinary(bool copied) {
    reset();FixtureDevice *d=[FixtureDevice make];uint32_t pixels=0x55,caller=0x77;
    AnnibaleMetalBuffer *b=buf(d,&pixels,copied?&caller:NULL,NULL);
    CHECK(![b annibaleHasSharedBacking]);AnnibaleMetalWork *w=work(b,d);
    [b release];CHECK(actual_upload(w,why,sizeof(why))==0);
    CHECK(captured(w)==0x55 && strcmp(events,"RT")==0);
    [w release];[d release];CHECK(!alive);
}
static void reject(unsigned which) {
    reset();FixtureDevice *d=[FixtureDevice make],*other=[FixtureDevice make];uint32_t pixels=0x11;
    AnnibaleMetalBuffer *b=buf(d,&pixels,&pixels,NULL);
    AnnibaleMetalWork *w=work(b,which==1?other:d);[b release];
    if(which==0)mesa.finish=NULL;
    if(which==2)d->dev.fail=true;
    CHECK(actual_upload(w,why,sizeof(why))==-1);
    CHECK(strcmp(events,which==2?"F":"")==0);
    CHECK(why[0] && captured(w)==0);
    [w release];[other release];[d release];CHECK(!alive);
}
static void legacy_dirty(void) {
    reset();FixtureDevice *d=[FixtureDevice make];uint32_t pixels=0x11;
    AnnibaleMetalBuffer *b=buf(d,&pixels,NULL,NULL);
    rw_buf_mark_gpu_dirty(b);d->dev.pending=&pixels;d->dev.value=0x66;
    AnnibaleMetalWork *w=work(b,d);[b release];
    CHECK(actual_upload(w,why,sizeof(why))==0);
    CHECK(captured(w)==0x66 && !rw_buf_exec_dirty_count && strcmp(events,"FRT")==0);
    [w release];[d release];CHECK(!alive);
}
static void gpu_nowait_path(void) {
    reset();FixtureDevice *d=[FixtureDevice make];uint32_t pixels=0x11;
    AnnibaleMetalBuffer *b=buf(d,&pixels,&pixels,NULL);AnnibaleMetalWork *w=work(b,d);[b release];
    nowait=true;CHECK(actual_upload(w,why,sizeof(why))==0 && strcmp(events,"G")==0);
    [w release];[d release];CHECK(!alive);
}
int main(int argc,char **argv) {
    if(argc==2 && strcmp(argv[1],"caller")==0){alias(false);return 0;}
    if(argc==2 && strcmp(argv[1],"iosurface")==0){alias(true);return 0;}
    alias(false);alias(true);ordinary(false);ordinary(true);
    reject(0);reject(1);reject(2);legacy_dirty();gpu_nowait_path();
    puts("PASS: shared caller/IOSurface alias waits before CPU read; ordinary and copied staging fast, missing/failed/cross-device completion refused; legacy dirty/nowait and ownership unchanged");
}
"""

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--branch-source",type=Path,default=DRIVER/"annibalemetal_blit.inc",
        help="actual CPU upload branch (old source should fail the alias fixture)")
    p.add_argument("--sanitize",action="store_true")
    p.add_argument("--alias",choices=("all","caller","iosurface"),default="all")
    args=p.parse_args()
    blit=args.branch_source.read_text(encoding="utf-8")
    marker="if (work->copyKind == RW_COPY_BUFFER_TEXTURE && mesa.texture_write)"
    begin=blit.index("#define RW_BUF_EXEC_DIRTY_CAP")
    end=blit.index("/* Blit calls only record work.",begin)
    props=(DRIVER/"annibalemetal_buffer_pipeline.inc").read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory(prefix="metal-alias-upload-") as tmp:
        d=Path(tmp);src=d/"fixture.m";exe=d/"fixture"
        src.write_text(PREFIX+block(props,"- (BOOL)annibaleHasSharedBacking")+"\n"+SUFFIX+
              blit[begin:end]+"\nstatic int actual_upload(AnnibaleMetalWork *work,char *why,size_t why_size){\n"+
              block(blit,marker)+"\nreturn -2;\n}\n"+HARNESS,encoding="utf-8")
        cc=shlex.split(os.environ.get("OBJC_CC","clang"))
        flags=["-O1","-Wall","-Wextra","-Werror","-x","objective-c"]
        if os.uname().sysname=="Linux":
            flags+=["-fobjc-runtime=gcc","-I"+subprocess.check_output(["gcc","-print-file-name=include"],text=True).strip()]
        if args.sanitize:flags+=["-fsanitize=address,undefined,bounds","-fno-sanitize-recover=all"]
        subprocess.run(cc+flags+[str(src),"-lobjc","-o",str(exe)],check=True)
        env=dict(os.environ)
        if args.sanitize:env["ASAN_OPTIONS"]="detect_leaks=0" # GNU ObjC class metadata survives process lifetime
        subprocess.run([str(exe),args.alias],check=True,env=env)
if __name__=="__main__":main()
