#!/usr/bin/env python3
"""Compile the exact selected Mesa/AIR decision code with a minimal host ABI.

This is a source-contract test, not a GPU simulator or a claim about fd750
pixels. It exercises ownership/GMEM decisions and the primitive-mode register
request in the actual patched source tree. --mode baseline reproduces the
original gaps; each opt-in experiment must fix only its own gap.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

def extract(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i+1]
    raise AssertionError(f"unterminated {signature}")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mesa-dir", type=Path, required=True)
    parser.add_argument("--mode", choices=("baseline","gmem-import","rog-order"),
                        required=True)
    a=parser.parse_args()
    src=a.mesa_dir/"src"
    fd=src/"gallium/drivers/freedreno"
    air=src/"compiler/air"
    res=(fd/"a6xx/fd6_resource.cc").read_text(encoding="utf-8")
    gmem=(fd/"freedreno_gmem.c").read_text(encoding="utf-8")
    emit=(fd/"a6xx/fd6_emit.cc").read_text(encoding="utf-8")
    render=(air/"air_metal_render_create.inc").read_text(encoding="utf-8")
    interface=(air/"air_interface.inc").read_text(encoding="utf-8")
    cached=(air/"air_metal_nircache.inc").read_text(encoding="utf-8")
    draw=(air/"air_metal_render_draw.inc").read_text(encoding="utf-8")

    # Ordinary coherent framebuffer fetch must remain unchanged. Metadata must
    # survive the AIR frontend/cache, and attachment count is descriptor-based
    # rather than shader-output-count-based.
    for marker in ("fb_fetch_output_coherent = true",
                   "uses_fbfetch_output = true","fbfetch_coherent = true",
                   "fbfetch_targets |= 1u << n","raster_order_groups |= 1u << group"):
        assert marker in interface, marker
    for field in ("fbfetch_targets","raster_order_groups"):
        assert f"blob_write_uint32(blob, info->{field})" in cached
        assert f"info->{field} = blob_read_uint32(blob)" in cached
    assert ".nr_cbufs = draw->color_count" in draw
    assert "if (draw->color_count != render->shape.color_count)" in draw
    assert "fb.cbufs[i] = surf[i]" in draw
    assert "render->blend = device->pipe->create_blend_state(device->pipe, blend)" in render
    # No missing-attachment fabrication: descriptor shape supplies formats
    # even for read-only attachments. Verify the ROG flag is forwarded only
    # in the ROG experiment and after the blend initialization.
    assignment = "blend.blend_coherent = render->finfo.raster_order_groups != 0;"
    assert (assignment in render) == (a.mode=="rog-order")
    if a.mode=="rog-order":
        assert render.index("blend_state_from_metal(shape, fs") < render.index(assignment)
        assert render.index(assignment) < render.index("cso_ok = render_create_gallium_states")
    # Use exact real function including old size/offset/pitch checks.
    layout = extract(res, "static bool\nlayout_resource_for_handle(")
    # Use the actual framebuffer attachment decision block, including
    # color, depth and layered paths; omit unrelated batch submission.
    attachment_check = gmem[gmem.index("   /* Layered rendering always needs bypass. */"):
                            gmem.index("   /* Tessellation doesn't seem to support tiled rendering")]
    # Extract, do not reimplement, the production mode-selection statements.
    body = extract(emit, "build_prim_mode(struct fd6_emit *emit")
    prim = body[body.index("   uint32_t prim_mode = NO_FLUSH;"):
                body.index("   return fd_crb")]

    prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#define PIPE_BIND_RENDER_TARGET 1U
#define PIPE_BIND_DEPTH_STENCIL 2U
#define PIPE_BIND_SHADER_IMAGE 4U
#define TILE6_LINEAR 0U
#define FD_DBG(x) false
#define mesa_loge(...) ((void)0)
struct pipe_resource { unsigned bind, format, height0, last_level, array_size, depth0;
    void *screen; uint64_t size; };
struct fdl_explicit_layout { unsigned offset, pitch, min_pitch_align; };
struct fdl_image_params { struct pipe_resource *prsc; bool ubwc; unsigned tile_mode; };
struct fdl_layout { bool ubwc; unsigned tile_mode,pitch0,cpp; uint64_t size; };
struct fd_resource { struct { struct pipe_resource b; } b; struct fdl_layout layout;
    uint64_t bo; bool sysmem_only; };
struct winsys_handle { unsigned offset,stride,plane; };
struct fd_screen { void *info; };
static struct fd_screen screen{};
static struct fd_screen *fd_screen(void *) { return &screen; }
static unsigned util_format_get_blocksize(unsigned) { return 4; }
static unsigned util_format_get_nblocksy(unsigned format,unsigned h) {
    unsigned block_height=format ? 4 : 1; return (h+block_height-1)/block_height;
}
static bool can_do_ubwc(struct pipe_resource *) { return true; }
static struct fdl_image_params fd_image_params(struct pipe_resource *r,bool u,unsigned t,unsigned) {
    return {r,u,t};
}
static bool fdl6_layout_image(struct fdl_layout *l,void *,struct fdl_image_params *p,
    struct fdl_explicit_layout *e) {
    l->ubwc=p->ubwc; l->tile_mode=p->tile_mode; l->pitch0=e->pitch;
    l->cpp=4; l->size=p->prsc->size; return true;
}
static uint64_t fd_bo_size(uint64_t bo) { return bo; }
struct pipe_surface { struct fd_resource *texture; unsigned first_layer,last_layer; };
struct pipe_framebuffer_state { unsigned nr_cbufs; pipe_surface cbufs[8],zsbuf; };
static struct fd_resource *fd_resource(struct fd_resource *r) { return r; }
enum {NO_FLUSH,FLUSH_PER_OVERLAP,FLUSH_PER_OVERLAP_AND_OVERWRITE};
struct fake_fs_info { bool uses_fbfetch_output,fbfetch_coherent; };
struct fake_fs { fake_fs_info fs; };
struct fake_blend { bool blend_coherent; };
struct fd6_emit { fake_fs *fs; };
struct fd_context { fake_blend *blend; };
'''
    harness=prefix+layout+r'''
static bool goes_sysmem(pipe_framebuffer_state *pfb) {
    bool sysmem=false;
'''+attachment_check+r'''
    return sysmem;
}
static uint32_t mode(bool fetch,bool coherent,bool blend,bool gmem) {
    fake_fs fs{{fetch,coherent}}; fake_blend bl{blend};
    fd6_emit e{&fs}; fd_context c{&bl};
    fd6_emit *emit=&e; fd_context *ctx=&c;
'''+prim+r'''
    return prim_mode;
}
static struct fd_resource image(unsigned height,unsigned mips,unsigned format,
                          uint64_t layout_size,uint64_t bo) {
    struct fd_resource r{};
    r.b.b={PIPE_BIND_RENDER_TARGET,format,height,mips,1,1,nullptr,layout_size};
    r.bo=bo; return r;
}
static bool import_image(struct fd_resource &r,unsigned tile=0,bool ubwc=false,unsigned offset=0) {
    winsys_handle h{offset,64,0};
    return layout_resource_for_handle(&r,&h,ubwc,tile);
}
int main() {
    constexpr bool fix_gmem=FIX_GMEM;
    constexpr bool fix_rog=FIX_ROG;
    auto aligned=image(8,0,0,512,4096);
    assert(import_image(aligned) && !aligned.sysmem_only);

    // BO extends past the five-row *logical subimage*, so padded layout fits
    // the whole BO but logically the next three rows can belong to another
    // plane/buffer region. A true import owns only five rows.
    auto sub=image(5,0,0,512,4096);
    assert(import_image(sub) && sub.sysmem_only==fix_gmem);
    auto offset_sub=image(5,0,0,640,4096);
    assert(import_image(offset_sub,0,false,128) && offset_sub.sysmem_only==fix_gmem);

    // Existing 0005 behavior: a one-level unpadded BO whose own rows fit is
    // accepted as sysmem; genuinely insufficient bytes are still rejected.
    auto tight=image(5,0,0,512,320); assert(import_image(tight) && tight.sysmem_only);
    auto short_bo=image(5,0,0,512,319); assert(!import_image(short_bo));
    auto mip=image(8,1,0,1024,4096);
    assert(import_image(mip) && mip.sysmem_only==fix_gmem);
    auto block_rows=image(8,0,1,256,4096);
    assert(import_image(block_rows) && block_rows.sysmem_only==fix_gmem);

    // No global sysmem switch; tiled and UBWC layouts retain their behavior.
    auto tiled=image(5,0,0,512,4096); assert(import_image(tiled,3,false) && !tiled.sysmem_only);
    auto compressed=image(5,0,0,512,4096); assert(import_image(compressed,3,true) && !compressed.sysmem_only);
    pipe_framebuffer_state fb{};
    assert(!goes_sysmem(&fb));
    fb.nr_cbufs=1; fb.cbufs[0]={&tight,0,0}; assert(goes_sysmem(&fb));
    fb.cbufs[0]={&aligned,0,0}; assert(!goes_sysmem(&fb));
    fb.cbufs[0]={&sub,0,0}; assert(goes_sysmem(&fb)==fix_gmem);
    fb.cbufs[0]={&aligned,0,1}; assert(goes_sysmem(&fb));
    fb.nr_cbufs=0; fb.zsbuf={&tight,0,0}; assert(goes_sysmem(&fb)==fix_gmem);
    fb.zsbuf={&aligned,0,0}; assert(!goes_sysmem(&fb));
    fb.zsbuf={&aligned,0,1}; assert(goes_sysmem(&fb));
    aligned.layout.pitch0=68; fb.zsbuf={&aligned,0,0}; assert(goes_sysmem(&fb)==fix_gmem);

    // All eight flag combinations in both GMEM and sysmem preserve the
    // ordinary framebuffer-fetch semantics. Only explicit coherent state
    // with *no* fbfetch changes in the ROG experiment.
    for(unsigned f=0; f<2; ++f) for(unsigned c=0; c<2; ++c)
        for(unsigned b=0; b<2; ++b) for(unsigned g=0; g<2; ++g) {
            bool requested=f || (fix_rog && b);
            unsigned expected=!requested ? NO_FLUSH :
                !g ? FLUSH_PER_OVERLAP_AND_OVERWRITE :
                (c||b) ? FLUSH_PER_OVERLAP : NO_FLUSH;
            assert(mode(f,c,b,g)==expected);
        }
    printf("import-subregion=%s, depth-sysmem=%s, ROG-only=%s; normal FBF unchanged\n",
        fix_gmem?"sysmem":"GMEM gap",fix_gmem?"sysmem":"ignored flag",
        fix_rog?"coherent primitive mode":"NO_FLUSH gap");
}
'''.replace("FIX_GMEM","true" if a.mode=="gmem-import" else "false").replace(
                "FIX_ROG","true" if a.mode=="rog-order" else "false")
    cxx = os.environ.get("CXX") or shutil.which("c++") or shutil.which("g++")
    assert cxx,"host C++ compiler required"
    with tempfile.TemporaryDirectory() as d:
        exe=Path(d)/"fd750-contract"
        subprocess.run([cxx,"-std=c++20","-Wall","-Wextra","-Werror","-x","c++","-",
                        "-o",str(exe)],input=harness,text=True,check=True)
        subprocess.run([str(exe)],check=True)
    print("fd750 source contract:",a.mode,"PASS (not a GPU pixel test)")

if __name__=="__main__": main()
