#!/usr/bin/env python3
"""Replay actual pinned AIR texture copy functions with a deterministic Gallium double.

ANNIBALE_AIR_DIR points at the patched source in the normal AIR build. For a
negative replay, point the variable at the exact original upstream source and
select --case cross-layer or --case overlap. No GPU, device or Apple runtime.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def extract(text, name):
    starts = list(re.finditer(r"^(?:static )?(?:unsigned|bool|int)\n" + name + r"\(", text, re.M))
    if len(starts) != 1:
        raise ValueError("not exactly one definition: " + name)
    start = starts[0].start()
    body = text.index("{", starts[0].end())
    depth = 0
    for end in range(body, len(text)):
        if text[end] == "{":
            depth += 1
        elif text[end] == "}":
            depth -= 1
            if depth == 0:
                return text[start:end + 1]
    raise ValueError("unterminated function: " + name)


HARNESS = r"""
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define RWA_LOCKED ((void)0)
enum { PIPE_TEXTURE_2D=1, PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_CUBE, PIPE_TEXTURE_CUBE_ARRAY, PIPE_TEXTURE_3D };
enum { PIPE_FORMAT_COLOR=1, PIPE_FORMAT_DEPTH, PIPE_FORMAT_COMPRESSED, PIPE_FORMAT_OTHER };
enum { PIPE_BIND_SAMPLER_VIEW=1, PIPE_USAGE_DEFAULT=0 };
enum { NLEVELS=2, NLAYERS=6, NXY=8 };
struct pipe_box { int x,y,z,width,height,depth; };
struct pipe_resource {
   unsigned target, format, nr_samples, last_level, width0, height0, depth0,
            array_size, bind, usage;
   int data[NLEVELS][NLAYERS][NXY][NXY];
   bool is_stage;
};
struct pipe_screen;
struct pipe_context {
   void (*resource_copy_region)(struct pipe_context *, struct pipe_resource *,
      unsigned, unsigned, unsigned, unsigned, struct pipe_resource *, unsigned,
      const struct pipe_box *);
};
struct pipe_screen {
   struct pipe_resource *(*resource_create)(struct pipe_screen *,
      const struct pipe_resource *);
};
struct rwa_device { struct pipe_context *pipe; struct pipe_screen *screen; };
struct rwa_texture {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct { unsigned pixel_format; } shape;
   void *chroma;
   unsigned first_level, num_levels, first_layer, layers;
   const char *format_name;
};
static unsigned copies, direct_overlap, stage_alloc, stage_free, written,
                finish_count, finish_flush;
static bool fail_alloc;
static unsigned checks;
static const char *active;

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%s: %s failed at %d\n", active, #cond, __LINE__); exit(1); } } while (0)
static unsigned u_minify(unsigned v,unsigned level) {
   return level >= 31 ? 1u : (v >> level) ? v >> level : 1u;
}
static void say(char *why,size_t n,const char *fmt,...) {
   va_list ap; va_start(ap,fmt); if(why && n) (void)vsnprintf(why,n,fmt,ap); va_end(ap);
}
static bool format_is_depth_stencil(unsigned f) { return f==PIPE_FORMAT_DEPTH; }
static bool util_format_is_compressed(unsigned f) { return f==PIPE_FORMAT_COMPRESSED; }
static unsigned util_format_get_blockwidth(unsigned f) { return f==PIPE_FORMAT_COMPRESSED?4u:1u; }
static unsigned util_format_get_blockheight(unsigned f) { return f==PIPE_FORMAT_COMPRESSED?4u:1u; }
static bool pvrtc_format(unsigned f) { (void)f; return false; }
static bool rgb2p_format(unsigned f) { (void)f; return false; }
static bool texture_require_backing(struct rwa_texture *t,const char *name,char *why,size_t n) {
   if(t && t->res) return true;
   say(why,n,"%s backing missing",name); return false;
}
static int buffer_texture_sync_aliases(struct rwa_texture *t,char *why,size_t n) {
   (void)t; (void)why; (void)n; return 0;
}
static void texture_written(struct rwa_texture *t) { CHECK(t!=NULL); ++written; }
static int finish_or_say_why(struct rwa_device *d,bool flush,const char *name,char *why,size_t n) {
   (void)d; (void)name; (void)why; (void)n; ++finish_count; finish_flush += flush; return 0;
}
static struct pipe_resource *create(struct pipe_screen *screen,const struct pipe_resource *tmpl) {
   (void)screen;
   if(fail_alloc) return NULL;
   struct pipe_resource *r=calloc(1,sizeof(*r)); CHECK(r!=NULL);
   *r=*tmpl; r->is_stage=true; ++stage_alloc; return r;
}
static void pipe_resource_reference(struct pipe_resource **p,struct pipe_resource *new_res) {
   CHECK(new_res==NULL && *p!=NULL && (*p)->is_stage);
   free(*p); *p=NULL; ++stage_free;
}
static void region_copy(struct pipe_context *ctx,struct pipe_resource *d,unsigned dl,
   unsigned dx,unsigned dy,unsigned dz,struct pipe_resource *s,unsigned sl,const struct pipe_box *b) {
   (void)ctx; ++copies;
   CHECK(dl<NLEVELS && sl<NLEVELS && dz<NLAYERS && b->z>=0 && b->z<NLAYERS);
   CHECK(b->x>=0 && b->y>=0 && b->width>0 && b->height>0 && b->depth==1);
   CHECK(dx+(unsigned)b->width<=u_minify(d->width0,dl));
   CHECK(dy+(unsigned)b->height<=u_minify(d->height0,dl));
   CHECK((unsigned)(b->x+b->width)<=u_minify(s->width0,sl));
   CHECK((unsigned)(b->y+b->height)<=u_minify(s->height0,sl));
   if(s==d && dl==sl && b->z==(int)dz &&
      b->x<(int)dx+b->width && (int)dx<b->x+b->width &&
      b->y<(int)dy+b->height && (int)dy<b->y+b->height) ++direct_overlap;
   /* Deliberately not memmove: the production code promises to stage true overlap. */
   for(int y=0;y<b->height;++y) for(int x=0;x<b->width;++x)
      d->data[dl][dz][dy+(unsigned)y][dx+(unsigned)x]=s->data[sl][b->z][b->y+y][b->x+x];
}
static struct pipe_screen screen={.resource_create=create};
static struct pipe_context pipe={.resource_copy_region=region_copy};
static struct rwa_device device={.pipe=&pipe,.screen=&screen};

__FUNCTIONS__

static void init(struct pipe_resource *r,unsigned target,int seed) {
   memset(r,0,sizeof(*r)); r->target=target; r->format=PIPE_FORMAT_COLOR;
   r->last_level=NLEVELS-1; r->width0=NXY; r->height0=NXY;
   r->depth0=1; r->array_size=target==PIPE_TEXTURE_2D?1:NLAYERS;
   for(unsigned l=0;l<NLEVELS;++l) for(unsigned z=0;z<NLAYERS;++z)
      for(unsigned y=0;y<NXY;++y) for(unsigned x=0;x<NXY;++x)
         r->data[l][z][y][x]=seed+1000*(int)l+100*(int)z+10*(int)y+(int)x;
}
static struct rwa_texture wrapper(struct pipe_resource *r,unsigned level,unsigned nlevels,
    unsigned base,unsigned nslices)
{
   return (struct rwa_texture){.device=&device,.res=r,.shape={.pixel_format=1},
      .first_level=level,.num_levels=nlevels,.first_layer=base,.layers=nslices,
      .format_name="fixture RGBA"};
}
static void reset(const char *name) {
   active=name; copies=direct_overlap=stage_alloc=stage_free=written=finish_count=finish_flush=0;
   fail_alloc=false; ++checks;
}
typedef int (*copy_fn)(struct rwa_texture *, unsigned, unsigned,
   const unsigned [3], struct rwa_texture *, unsigned, unsigned,
   const unsigned [3], const unsigned [3], char *, size_t);
static void check_copy_fmt(const char *name,unsigned target,unsigned format,bool same_res,
   unsigned slbase,unsigned slrel,unsigned dlbase,unsigned dlrel,
   unsigned szbase,unsigned szrel,unsigned dzbase,unsigned dzrel,
   unsigned sx,unsigned dx,unsigned sy,unsigned dy,unsigned w,unsigned h,
   unsigned want_copies,unsigned want_stage,bool wait)
{
   struct pipe_resource source,other;
   init(&source,target,10000); init(&other,target,20000);
   source.format=format; other.format=format;
   struct pipe_resource *dest=same_res?&source:&other;
   struct pipe_resource before_source=source, expected=*dest;
   struct rwa_texture s=wrapper(&source,slbase,NLEVELS-slbase,szbase,source.array_size-szbase);
   struct rwa_texture d=wrapper(dest,dlbase,NLEVELS-dlbase,dzbase,dest->array_size-dzbase);
   unsigned sl=slbase+slrel, dl=dlbase+dlrel, sz=szbase+szrel, dz=dzbase+dzrel;
   reset(name);
   CHECK(sl<NLEVELS && dl<NLEVELS && sz<source.array_size && dz<dest->array_size);
   unsigned from[3]={sx,sy,0},to[3]={dx,dy,0},size[3]={w,h,1}; char why[160]={0};
   for(unsigned y=0;y<h;++y) for(unsigned x=0;x<w;++x)
      expected.data[dl][dz][dy+y][dx+x]=before_source.data[sl][sz][sy+y][sx+x];
   copy_fn call=wait?rwa_texture_copy:rwa_texture_copy_nowait;
   CHECK(call(&s,slrel,szrel,from,&d,dlrel,dzrel,to,size,why,sizeof(why))==0);
   if(memcmp(dest->data,expected.data,sizeof(expected.data))!=0) {
      for(unsigned l=0;l<NLEVELS;++l) for(unsigned z=0;z<NLAYERS;++z)
         for(unsigned y=0;y<NXY;++y) for(unsigned x=0;x<NXY;++x)
            if(dest->data[l][z][y][x]!=expected.data[l][z][y][x]) {
               fprintf(stderr,"%s: wrong pixel at dst(level=%u,z=%u,row=%u,x=%u): got %d expected %d (copies %u, staged %u)\n",
                       name,l,z,y,x,dest->data[l][z][y][x],expected.data[l][z][y][x],copies,stage_alloc);
               exit(1);
            }
      exit(1);
   }
   if(!same_res) CHECK(memcmp(source.data,before_source.data,sizeof(source.data))==0);
   CHECK(copies==want_copies && stage_alloc==want_stage && stage_free==want_stage);
   CHECK(direct_overlap==0 && written==1 && finish_count==(unsigned)wait);
   CHECK(finish_flush==(unsigned)(wait && want_copies!=0));
}
static void check_copy(const char *name,unsigned target,bool same_res,
   unsigned slbase,unsigned slrel,unsigned dlbase,unsigned dlrel,
   unsigned szbase,unsigned szrel,unsigned dzbase,unsigned dzrel,
   unsigned sx,unsigned dx,unsigned sy,unsigned dy,unsigned w,unsigned h,
   unsigned want_copies,unsigned want_stage,bool wait)
{
   check_copy_fmt(name,target,PIPE_FORMAT_COLOR,same_res,
      slbase,slrel,dlbase,dlrel,szbase,szrel,dzbase,dzrel,
      sx,dx,sy,dy,w,h,want_copies,want_stage,wait);
}
static void reject_box(const char *name,unsigned target,unsigned format,unsigned samples,
                       unsigned sl,unsigned slice,unsigned fx,unsigned fy,unsigned oz,
                       unsigned dx,unsigned dy,unsigned w,unsigned h,unsigned depth,bool oom) {
   struct pipe_resource r; init(&r,target,10000); r.format=format; r.nr_samples=samples;
   struct pipe_resource before=r;
   struct rwa_texture s=wrapper(&r,0,2,0,r.array_size);
   struct rwa_texture d=wrapper(&r,0,2,0,r.array_size);
   unsigned from[3]={fx,fy,oz},to[3]={dx,dy,0},size[3]={w,h,depth};
   char why[160]={0};
   reset(name); fail_alloc=oom;
   CHECK(rwa_texture_copy_nowait(&s,sl,slice,from,&d,0,0,to,size,why,sizeof(why))<0);
   CHECK(why[0]!=0 && memcmp(r.data,before.data,sizeof(r.data))==0);
   CHECK(copies==0 && stage_alloc==0 && stage_free==0 && written==0 && finish_count==0);
}
static void reject(const char *name,unsigned target,unsigned format,unsigned samples,
                   unsigned sl,unsigned slice,unsigned oz,unsigned depth,bool oom) {
   reject_box(name,target,format,samples,sl,slice,0,0,oz,1,0,3,2,depth,oom);
}
static bool selected(const char *sel,const char *name) { return !strcmp(sel,"all") || !strcmp(sel,name); }
int main(int argc,char **argv) {
   const char *sel=argc==2?argv[1]:"all";
   /* same relative slice 0, different physical layer, same xy: copy, not no-op */
   if(selected(sel,"cross-layer")) {
      check_copy("cross-layer",PIPE_TEXTURE_2D_ARRAY,true,
         0,0,0,0,0,0,1,0,0,0,0,0,3,2,1,0,false);
      check_copy("cube cross-face",PIPE_TEXTURE_CUBE,true,
         0,0,0,0,0,0,1,0,0,0,0,0,3,2,1,0,false);
   }
   /* different relative slices but same resource layer, overlap: must stage */
   if(selected(sel,"overlap")) {
      check_copy("overlap",PIPE_TEXTURE_2D_ARRAY,true,
         0,0,0,0,0,1,1,0,0,1,0,0,4,2,2,1,false);
      check_copy("cube overlap",PIPE_TEXTURE_CUBE,true,
         0,0,0,0,0,1,1,0,0,1,0,0,4,2,2,1,false);
   }
   if(selected(sel,"same-physical")) check_copy("same-physical",PIPE_TEXTURE_2D_ARRAY,true,
      0,0,0,0,0,2,2,0,1,1,1,1,3,2,0,0,true);
   if(selected(sel,"ordinary")) {
      check_copy("same-slice overlap",PIPE_TEXTURE_2D,true,
         0,0,0,0,0,0,0,0,0,1,0,0,4,2,2,1,true);
      check_copy("same-slice exact",PIPE_TEXTURE_2D,true,
         0,0,0,0,0,0,0,0,0,0,0,0,4,2,0,0,false);
      check_copy("same-slice disjoint",PIPE_TEXTURE_2D_ARRAY,true,
         0,0,0,0,0,1,1,0,0,4,0,0,2,2,1,0,false);
      check_copy("cube face-to-face",PIPE_TEXTURE_CUBE,false,
         0,0,0,0,0,2,0,5,0,0,0,0,4,4,1,0,true);
      check_copy_fmt("block-aligned compressed",PIPE_TEXTURE_2D,PIPE_FORMAT_COMPRESSED,true,
         0,0,0,0,0,0,0,0,0,4,0,4,4,4,1,0,true);
      check_copy("separate resource",PIPE_TEXTURE_2D_ARRAY,false,
         0,0,0,0,0,1,1,0,0,0,0,0,3,2,1,0,true);
      check_copy("different physical-layer overlapping xy",PIPE_TEXTURE_2D_ARRAY,true,
         0,0,0,0,1,0,2,0,0,1,0,0,4,2,1,0,true);
   }
   if(selected(sel,"mip")) {
      check_copy("different physical mip",PIPE_TEXTURE_2D_ARRAY,true,
         0,0,1,0,0,0,0,0,0,0,0,0,3,2,1,0,false);
      check_copy("same physical mip and layer",PIPE_TEXTURE_2D_ARRAY,true,
         0,1,1,0,0,1,1,0,0,1,0,0,3,2,2,1,true);
   }
   if(selected(sel,"rejections")) {
      reject("3D target",PIPE_TEXTURE_3D,PIPE_FORMAT_COLOR,1,0,0,0,1,false);
      reject("multisample",PIPE_TEXTURE_2D,PIPE_FORMAT_COLOR,4,0,0,0,1,false);
      reject("depth format",PIPE_TEXTURE_2D,PIPE_FORMAT_DEPTH,1,0,0,0,1,false);
      reject_box("unaligned compressed origin",PIPE_TEXTURE_2D,PIPE_FORMAT_COMPRESSED,1,0,0,1,0,0,0,0,4,4,1,false);
      reject_box("unaligned compressed size",PIPE_TEXTURE_2D,PIPE_FORMAT_COMPRESSED,1,0,0,0,0,0,0,0,3,4,1,false);
      reject("out of bounds mip",PIPE_TEXTURE_2D_ARRAY,PIPE_FORMAT_COLOR,1,2,0,0,1,false);
      reject("out of bounds slice",PIPE_TEXTURE_2D_ARRAY,PIPE_FORMAT_COLOR,1,0,NLAYERS,0,1,false);
      reject("nonzero z",PIPE_TEXTURE_2D_ARRAY,PIPE_FORMAT_COLOR,1,0,0,1,1,false);
      reject("nonunit depth",PIPE_TEXTURE_2D_ARRAY,PIPE_FORMAT_COLOR,1,0,0,0,2,false);
      reject("staging allocation failure",PIPE_TEXTURE_2D_ARRAY,PIPE_FORMAT_COLOR,1,0,0,0,1,true);
   }
   CHECK(checks>0);
   printf("test-air-copy-layer: PASS %u scenarios (%s)\n",checks,sel);
   return 0;
}
"""


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--case", choices=("all","cross-layer","overlap","same-physical","ordinary","mip","rejections"), default="all")
    a=p.parse_args()
    air=Path(os.environ["ANNIBALE_AIR_DIR"])
    alloc=(air/"air_metal_allocation.inc").read_text()
    copy=(air/"air_metal_copy.inc").read_text()
    functions="\n\n".join([
        extract(alloc,"texture_levels"),extract(alloc,"resource_level"),
        extract(copy,"copy_texture_box"),extract(copy,"do_texture_copy"),
        extract(copy,"rwa_texture_copy"),extract(copy,"rwa_texture_copy_nowait"),
    ])
    with tempfile.TemporaryDirectory(prefix="air-copy-layer-") as tmp:
        src=Path(tmp)/"fixture.c"; exe=Path(tmp)/"fixture"
        src.write_text(HARNESS.replace("__FUNCTIONS__",functions))
        subprocess.run(["clang","-std=c11","-Wall","-Wextra","-Werror","-g",
                        "-fsanitize=address,undefined","-fno-sanitize-recover=all",
                        str(src),"-o",str(exe)],check=True)
        subprocess.run([str(exe),a.case],check=True)
if __name__=="__main__":
    main()
