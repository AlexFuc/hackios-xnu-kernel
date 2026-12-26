#!/usr/bin/env python3
"""Ordinary synthetic plane geometry; no kernel/service/device access."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "xnu/files/iokit/Kernel/MiniM2Scaler.cpp"

def extract(text):
    def part(a, b):
        start = text.index(a)
        return text[start:text.index(b, start)]
    # Only ordinary pixel math/format dispatch. No driver or client operations.
    return (
        part("#define FOURCC", "enum {\n\tkM2MethodCaptureSurface")
        + part("enum {\n\tkM2FlagFlipH", "struct m2scaler_req")
        + part("static inline int32_t\nclampS32", 'extern "C" void proc_selfname')
        + "\nstatic void m2LogTransfer(const m2scaler_req *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}\n"
        + part("static inline uint8_t\nm2RoundedByte", "static void\nm2ComputeHistogram")
    )

HARNESS = r"""
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>

#define bcopy(src,dst,n) std::memmove((dst),(src),(n))
#define bzero(dst,n) std::memset((dst),0,(n))
#define IOLog(...) ((void)0)
#define MINISURF_MAX_PLANES 2
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess=0, kIOReturnBadArgument=1,
    kIOReturnUnsupported=2, kIOReturnAborted=3;

// Ordinary fields only, not an ABI mock; no handles, callbacks or kernel interaction.
struct m2scaler_req {
    uint64_t flags=0, srcXFixed16=0, srcYFixed16=0, srcWFixed16=0, srcHFixed16=0;
    uint32_t dstX=0, dstY=0, dstW=0, dstH=0, alphaOverride=0;
};
struct minisurf_plane {
    uint32_t width=0, height=0, bytesPerElement=0, bytesPerRow=0, offset=0;
};
struct MiniIOSurface {
    uint8_t *kpixels=nullptr;
    struct {
        uint32_t planeCount=0, width=0, height=0, bytesPerElement=0,
            bytesPerRow=0, offset=0, allocSize=0, pixelFormat=0;
    } info;
    minisurf_plane planes[2];
};
#include "ordinary_pixel_math.inc"

using Bytes = std::vector<uint8_t>;
struct Geometry { uint32_t x16,y16,w16,h16, preW, preH; };
static unsigned cases=0, fails=0;
enum Group { PlanePlain, PlaneExact, PlaneNearest, PlaneLinear, DispatchPlain,
    DispatchNearest, DispatchLinear, BGRA, Other, GroupCount };
static const char *groupName[GroupCount]={"plain_plane", "exact_transformed_same_width",
    "transformed_plane_nearest", "transformed_plane_bilinear", "plain_biplanar_dispatch",
    "transformed_dispatch_nearest", "transformed_dispatch_bilinear", "bgra_legacy", "explicit_and_empty"};
static unsigned groupCases[GroupCount]={}, groupFails[GroupCount]={};
static constexpr uint32_t F=65536;
static void result(bool ok, const char *name, unsigned a=0, unsigned b=0, unsigned c=0,
    unsigned d=0, unsigned e=0) {
    Group group=Other;
    if (!std::strcmp(name,"plane")) {
        group=e==0?PlanePlain:((a==3 || a==6) && (c==0 || c==3)?PlaneExact:
            (d?PlaneNearest:PlaneLinear));
    } else if (!std::strcmp(name,"biplanar_dispatch")) {
        group=d==0?DispatchPlain:(c?DispatchNearest:DispatchLinear);
    } else if (!std::strcmp(name,"bgra_regression")) {
        group=BGRA;
    }
    ++cases; ++groupCases[group];
    if (!ok) {
        ++fails; ++groupFails[group];
        if (fails<=28) std::printf("FAIL %s %u %u %u %u %u\n",name,a,b,c,d,e);
    }
}

static uint32_t read(const uint8_t *p, bool wide, unsigned stride, unsigned channels,
    unsigned x, unsigned y, unsigned c) {
    const auto *q = p + y*stride + (x*channels+c)*(wide?2:1);
    if (!wide) return unsigned(*q)*256;
    uint16_t value;
    std::memcpy(&value,q,2);
    return value;
}
static void put(uint8_t *p, bool wide, unsigned stride, unsigned channels,
    unsigned x, unsigned y, unsigned c, uint32_t v) {
    auto *q = p + y*stride + (x*channels+c)*(wide?2:1);
    if (!wide) { *q = uint8_t(std::min((v+128u)/256u,255u)); return; }
    uint16_t word=uint16_t(v);
    std::memcpy(q,&word,2);
}

// Independent forward orientation after a scalar resize. No call to production scaler
// to generate the reference. 64-bit direct four-term sum, not production factorization.
static void expectPlane(const uint8_t *src, unsigned sw, unsigned sh, unsigned sp,
    bool swide, uint8_t *dst, unsigned dp, bool dwide, unsigned channels,
    Geometry g, unsigned dx, unsigned dy, bool nearest, unsigned transform) {
    const uint64_t stepX=g.w16/g.preW, stepY=g.h16/g.preH;
    const bool rot=transform & 4, fh=transform & 1, fv=transform & 2;
    const unsigned width=rot?g.preH:g.preW, height=rot?g.preW:g.preH;
    for (unsigned y=0; y<g.preH; ++y) {
        for (unsigned x=0; x<g.preW; ++x) {
            uint64_t fx=g.x16+x*stepX+(nearest?stepX/2:0);
            uint64_t fy=g.y16+y*stepY+(nearest?stepY/2:0);
            unsigned x0=std::min<unsigned>(fx/F,sw-1), y0=std::min<unsigned>(fy/F,sh-1);
            unsigned x1=std::min(x0+1,sw-1), y1=std::min(y0+1,sh-1);
            unsigned wx=nearest?0:(fx/256)%256, wy=nearest?0:(fy/256)%256;
            unsigned u=rot?g.preH-1-y:x, v=rot?x:y;
            if (fh) u=width-1-u;
            if (fv) v=height-1-v;
            for (unsigned c=0;c<channels;++c) {
                uint64_t sum =
                    uint64_t(read(src,swide,sp,channels,x0,y0,c))*(256-wx)*(256-wy)
                    + uint64_t(read(src,swide,sp,channels,x1,y0,c))*wx*(256-wy)
                    + uint64_t(read(src,swide,sp,channels,x0,y1,c))*(256-wx)*wy
                    + uint64_t(read(src,swide,sp,channels,x1,y1,c))*wx*wy;
                put(dst,dwide,dp,channels,dx+u,dy+v,c,(sum+32768)/65536);
            }
        }
    }
}

static void planeCase(Geometry g, unsigned gi, unsigned channels, bool swide, bool dwide,
    bool nearest, unsigned transform) {
    constexpr unsigned sw=7, sh=5, dx=2, dy=1;
    unsigned ow=(transform&4)?g.preH:g.preW, oh=(transform&4)?g.preW:g.preH;
    unsigned dw=ow+dx+3, dh=oh+dy+2;
    unsigned sp=sw*channels*(swide?2:1)+12, dp=dw*channels*(dwide?2:1)+16;
    Bytes src(sh*sp,0xdb), got(dh*dp,0xa5), exp(got);
    for (unsigned y=0;y<sh;++y)
        for(unsigned x=0;x<sw;++x)
            for(unsigned c=0;c<channels;++c) {
                unsigned value=(x*65521u+y*14117u+c*53231u+x*y*307u+0x80)&65535;
                if (!swide) value=(value&0xff00);
                put(src.data(),swide,sp,channels,x,y,c,value);
            }
    const Bytes before(src);
    expectPlane(src.data(),sw,sh,sp,swide,exp.data(),dp,dwide,channels,g,dx,dy,nearest,transform);
    bool ok=m2ScalePlane(src.data(),sw,sh,sp,swide,got.data(),dw,dh,dp,dwide,
        channels,g.x16,g.y16,g.w16,g.h16,dx,dy,ow,oh,nearest,transform,nullptr,0);
    result(ok && got==exp && src==before,"plane",gi,channels,2*swide+dwide,nearest,transform);
}

static void blackWhiteGolden() {
    const uint8_t src[]={0,255,0,255};
    uint8_t dst[16]={};
    const uint8_t row[]={0,128,255,255};
    bool ok=m2ScalePlane(src,2,2,2,false,dst,4,4,4,false,1,0,0,2*F,2*F,
        0,0,4,4,false,kM2FlagFlipV,nullptr,0);
    for (unsigned y=0;y<4;++y) ok=ok && !std::memcmp(dst+y*4,row,4);
    result(ok,"explicit_2_to_4_flip_bilinear");
    const uint8_t srcN[]={10,20,30,40,50,60,70,80};
    uint8_t dstN[2]={};
    ok=m2ScalePlane(srcN,4,2,4,false,dstN,2,1,2,false,1,0,0,4*F,2*F,
        0,0,2,1,true,kM2FlagFlipH,nullptr,0);
    result(ok && dstN[0]==80 && dstN[1]==60,"explicit_nearest_downscale_flip");
}

struct Surface {
    MiniIOSurface s{};
    Bytes data;
    Surface(unsigned fmt,unsigned w,unsigned h,bool bi,bool wide,unsigned bpe=4,unsigned hsub=2,unsigned vsub=2) {
        unsigned pcount=bi?2:1, size=16;
        s.info.planeCount=bi?2:0; s.info.width=w; s.info.height=h; s.info.pixelFormat=fmt;
        for(unsigned p=0;p<pcount;++p) {
            unsigned pw=p?w/hsub:w, ph=p?h/vsub:h;
            unsigned e=bi?(p?2:1)*(wide?2:1):bpe, stride=pw*e+16;
            s.planes[p]={pw,ph,e,stride,bi?size:0};
            if(!bi) {s.info.offset=size; s.info.bytesPerElement=e; s.info.bytesPerRow=stride;}
            size+=stride*ph;
        }
        data.assign(size+16,0xa5);
        s.info.allocSize=data.size(); s.kpixels=data.data();
    }
    uint8_t *base(unsigned p) {return data.data()+(s.info.planeCount?s.planes[p].offset:s.info.offset);}
};

static unsigned yuvFormat(unsigned layout,bool wide,bool full) {
    const char suffix=layout==0?'0':layout==1?'2':'4';
    const char second=layout==2?'4':'2';
    if (wide) return FOURCC('x',full?'f':'4',second,suffix);
    return FOURCC('4',second,suffix,full?'f':'v');
}

static void biplanarDispatch(bool swide,bool dwide,bool nearest,unsigned transform,
    bool crop,unsigned sLayout,unsigned dLayout,bool full) {
    unsigned shsub=sLayout==2?1:2, svsub=sLayout==0?2:1;
    unsigned dhsub=dLayout==2?1:2, dvsub=dLayout==0?2:1;
    const unsigned sfmt=yuvFormat(sLayout,swide,full), dfmt=yuvFormat(dLayout,dwide,full);
    Surface a(sfmt,10,8,true,swide,4,shsub,svsub), b(dfmt,16,14,true,dwide,4,dhsub,dvsub);
    m2scaler_req q{};
    q.flags=transform|(nearest?kM2FlagNearestFilter:0);
    q.srcXFixed16=crop?2*F:0; q.srcYFixed16=crop?2*F:0;
    q.srcWFixed16=crop?6*F:10*F; q.srcHFixed16=crop?4*F:8*F;
    q.dstX=2; q.dstY=2; q.dstW=8; q.dstH=10;
    Bytes exp(b.data);
    for(unsigned p=0;p<2;++p) {
        const auto &sp=a.s.planes[p], &dp=b.s.planes[p];
        for (unsigned y=0;y<sp.height;++y)
            for(unsigned x=0;x<sp.width;++x)
                for(unsigned c=0;c<=p;++c) {
                    unsigned val=(x*8137+y*15139+c*21221+x*y*3)&65535;
                    if(!swide) val&=0xff00;
                    put(a.base(p),swide,sp.bytesPerRow,p+1,x,y,c,val);
                }
        const unsigned sdx=p?shsub:1, sdy=p?svsub:1, ddx=p?dhsub:1, ddy=p?dvsub:1;
        const unsigned ow=q.dstW/ddx, oh=q.dstH/ddy;
        Geometry g={unsigned(q.srcXFixed16/sdx),unsigned(q.srcYFixed16/sdy),
            unsigned(q.srcWFixed16/sdx),unsigned(q.srcHFixed16/sdy),
            transform&4?oh:ow, transform&4?ow:oh};
        expectPlane(a.base(p),sp.width,sp.height,sp.bytesPerRow,swide,
            exp.data()+dp.offset,dp.bytesPerRow,dwide,p+1,g,q.dstX/ddx,q.dstY/ddy,nearest,transform);
    }
    const Bytes before(a.data);
    result(m2ExecuteTransfer(&q,&a.s,&b.s,nullptr,0)==kIOReturnSuccess && b.data==exp
        && a.data==before,"biplanar_dispatch",swide,dwide,nearest,transform,16*sLayout+4*dLayout+2*crop+full);
}

static void bgraRegression(unsigned transform,bool scaled,bool reorder) {
    // Point-sampled general CSC remains unchanged. Exact 1:1 orientation and existing
    // no-transform scaled BGRA/RGBA output are ordinary compatibility checks.
    const unsigned pw=scaled?6:4, ph=scaled?5:3;
    Surface a(FOURCC('B','G','R','A'),6,5,false,false);
    Surface b(reorder?FOURCC('R','G','B','A'):FOURCC('B','G','R','A'),12,12,false,false);
    const unsigned dx=2,dy=3;
    m2scaler_req q{};
    q.flags=transform; q.srcXFixed16=F; q.srcYFixed16=F; q.srcWFixed16=4*F; q.srcHFixed16=3*F;
    q.dstX=dx; q.dstY=dy; q.dstW=(transform&4)?ph:pw; q.dstH=(transform&4)?pw:ph;
    Bytes exp(b.data);
    for(unsigned y=0;y<5;++y) for(unsigned x=0;x<6;++x)
        for(unsigned c=0;c<4;++c)
            a.base(0)[y*a.s.planes[0].bytesPerRow+4*x+c]=uint8_t(71*c+17*x+31*y);
    for(unsigned y=0;y<ph;++y) for(unsigned x=0;x<pw;++x) {
        unsigned sx=1+(4*x)/pw,sy=1+(3*y)/ph;
        unsigned u=(transform&4)?ph-1-y:x, v=(transform&4)?x:y;
        if(transform&1) u=q.dstW-1-u;
        if(transform&2) v=q.dstH-1-v;
        const uint8_t *in=a.base(0)+sy*a.s.planes[0].bytesPerRow+4*sx;
        uint8_t *out=exp.data()+b.s.info.offset+(dy+v)*b.s.planes[0].bytesPerRow+4*(dx+u);
        for(unsigned c=0;c<4;++c) out[c]=in[(reorder && (c==0 || c==2))?2-c:c];
    }
    result(m2ExecuteTransfer(&q,&a.s,&b.s,nullptr,0)==kIOReturnSuccess && b.data==exp,
        "bgra_regression",transform,scaled,reorder);
}

static void abortedAndEmpty() {
    uint8_t src[4]={1,2,3,4}, dst[64], exp[64];
    std::memset(dst,0xa5,sizeof dst); std::memcpy(exp,dst,sizeof dst);
    volatile uint32_t abort=2;
    result(!m2ScalePlane(src,2,2,2,false,dst,4,4,8,false,1,0,0,2*F,2*F,
        0,0,4,4,false,kM2FlagRotate90,&abort,1) && !std::memcmp(dst,exp,sizeof dst),
        "ordinary_cancel_before_write");
    result(m2ScalePlane(src,2,2,2,false,dst,4,4,8,false,1,0,0,2*F,2*F,
        4,0,4,4,false,kM2FlagFlipH,nullptr,0) && !std::memcmp(dst,exp,sizeof dst),
        "empty_destination");
}

int main() {
    blackWhiteGolden();
    const Geometry geoms[]={
        {0,0,7*F,5*F,13,11},                 // magnification / clamped outer samples
        {0,0,7*F,5*F,3,2},                   // minification
        {0,0,7*F,5*F,3,9},                   // different axis scales
        {F,F,5*F,3*F,5,3},                   // exact integer crop, unchanged 1:1 path
        {F+0x7200,0x8100,5*F+0x2100,3*F+0x8100,9,7}, // fractional offsets/extents
        {0,0,7*F,5*F,1,7},                   // singleton destination axis
        {0,0,7*F,5*F,7,5},                   // full frame copy for both storage widths
    };
    for(unsigned i=0;i<std::size(geoms);++i)
      for(unsigned channels=1;channels<=2;++channels)
       for(unsigned sw=0;sw<2;++sw) for(unsigned dw=0;dw<2;++dw)
        for(unsigned nearest=0;nearest<2;++nearest)
         for(unsigned t=0;t<8;++t) planeCase(geoms[i],i,channels,sw,dw,nearest,t);
    // Even destination crop for all normal local chroma plane dimensions. This
    // checks plane math of 4:2:0 / 4:2:2 / 4:4:4, not absolute chroma siting.
    for(unsigned sl=0;sl<3;++sl) for(unsigned dl=0;dl<3;++dl)
     for(unsigned full=0;full<2;++full)
      for(unsigned sw=0;sw<2;++sw) for(unsigned dw=0;dw<2;++dw)
       for(unsigned n=0;n<2;++n) for(unsigned t=0;t<8;++t) for(unsigned crop=0;crop<2;++crop)
        biplanarDispatch(sw,dw,n,t,crop,sl,dl,full);
    for(unsigned t=0;t<8;++t) for(unsigned r=0;r<2;++r)
      for(unsigned scaled=0;scaled<2;++scaled) bgraRegression(t,scaled,r);
    abortedAndEmpty();
    for(unsigned i=0;i<GroupCount;++i)
        std::printf("%s %u/%u\n",groupName[i],groupCases[i]-groupFails[i],groupCases[i]);
    std::printf("ordinary geometry: %u/%u pass (%u failed)\n",cases-fails,cases,fails);
    return fails?1:0;
}
"""

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source", type=Path, default=SOURCE)
    p.add_argument("--no-sanitize", action="store_true", help="for host compilers without sanitizer runtime")
    args = p.parse_args()
    body = extract(args.source.read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory(prefix="m2-geometry-") as dirname:
        folder = Path(dirname)
        (folder/"ordinary_pixel_math.inc").write_text(body, encoding="utf-8")
        cpp = folder/"geometry.cpp"
        cpp.write_text(HARNESS, encoding="utf-8")
        exe = folder/("geometry.exe" if os.name=="nt" else "geometry")
        cmd = [os.getenv("CXX", "clang++"), "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror"]
        if not args.no_sanitize:
            cmd += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        subprocess.run(cmd + [str(cpp), "-o", str(exe)], check=True)
        return subprocess.run([str(exe)]).returncode

if __name__ == "__main__":
    raise SystemExit(main())
