/* Run with test-framebuffer-yuv-composite.py. Use the real showLayers,
 * plane validators, conversion and blending; stub only the OS and scanout. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "MiniFramebufferIsland.h"
#include "MiniFramebufferSwap.h"

#define MINISURF_ABI26 26
struct minisurf_plane { uint32_t width,height,bytesPerRow,bytesPerElement,offset; };
struct MiniIOSurface {
    struct { uint32_t width,height,bytesPerRow,bytesPerElement,offset,planeCount,pixelFormat,allocSize; } info{};
    uint8_t *kpixels=nullptr, *kbase=nullptr;
    unsigned sharedABI=MINISURF_ABI26;
    minisurf_plane planes[2]{};
    const uint8_t *shared() const { return kbase; }
    const uint8_t *pixels() const { return kpixels + info.offset; }
};
struct RowTiming {};
static uint64_t clock_us=1000;
static bool fail_alloc=false;
static unsigned allocations=0;
static void *allocWords(size_t n) { ++allocations; return fail_alloc ? nullptr : malloc(n*4); }
#define IONew(t,n) ((t *)allocWords(n))
#define IODelete(p,t,n) free(p)
static void IOLog(const char *,...) {}
#define kPEGraphicsMode 1
static void PE_initialize_console(void*,int) {}
static void flip_whole() {}
static void flip_dpu_scale_fallback() {}
static unsigned flip_target_slot() { return 0; }
static bool annibale_platform_is_waffle() { return true; }
static uint64_t mach_absolute_time() { return clock_us; }
static uint64_t micros(uint64_t t) { return t; }
static uint32_t swapWord(const uint8_t *p, unsigned off) { uint32_t x; memcpy(&x,p+off,4); return x; }
struct IOMobileFramebuffer {
    uint32_t fWidth,fHeight,fPanelWidth,fPanelHeight,fRowBytes;
    uint8_t *fBase; bool fGraphics=true,fIslandFresh=false,fSingleLayer=false,fLastAllDirty=false;
    unsigned fStatSurfaces[8]{}, fLayersShown=0, fVideoLogs=0, fVideoTop=0, fVideoRows=0, fVideoLeft=0, fVideoRight=0;
    uint64_t fVideoAtUs=0, fVideoAllocationRetryUs=0;
    uint32_t fVideoCapacity=0,*fVideoBand=nullptr,*fVideoCols=nullptr;
    fb_island_mask fIsland{};
    unsigned fRowHashRows=0,fAllChangedSeq=0,fRowSeq=0,fBufferSeq[1]{},fLastBufSeqAfter=0;
    int fLastBy0=0,fLastBy1=0; unsigned singles=0;
    ~IOMobileFramebuffer(){ free(fVideoBand); free(fVideoCols); }
    bool islandCovers(int,int,int,int) const { return false; }
    void islandPanel(){for(int y=fIsland.y0; y<fIsland.y0+fIsland.h; ++y) fb_island_row(&fIsland,y,(uint32_t *)(fBase+y*fRowBytes),false); fIslandFresh=false;}
    void drawLayer(MiniIOSurface *,const int32_t *,const int32_t *, RowTiming*) { singles++; }
    void compositeLayerOver(MiniIOSurface *,const int32_t *,const int32_t *);
    bool drawYuvLayer(MiniIOSurface *,const int32_t *,const int32_t *,bool);
    void showLayers(const uint8_t *, MiniIOSurface **, uint32_t, bool, uint32_t *, MiniIOSurface **, bool*, RowTiming*);
};
#include "MiniFramebufferYuv.inc"
int main() {
    const uint32_t w=8,h=1040;
    std::vector<uint32_t> panel(w*h), ui(w*h), hud(1,0xffbb0011u);
    std::vector<uint8_t> nv12(6); // 2x2 luma + 1 UV sample
    nv12.assign({235,235,235,235,128,128});
    MiniIOSurface over, video, control;
    over.info={w,h,4*w,4,0,0,FOURCC('B','G','R','A'),4*w*h}; over.kpixels=(uint8_t*)ui.data();
    video.info={2,2,2,1,0,2,FOURCC('4','2','0','v'),6}; video.kpixels=nv12.data();
    video.planes[0]={2,2,2,1,0}; video.planes[1]={1,1,2,2,4};
    control.info={1,1,4,4,0,0,FOURCC('B','G','R','A'),4}; control.kpixels=(uint8_t*)hud.data();
    IOMobileFramebuffer fb{};
    fb.fBase=(uint8_t*)panel.data(); fb.fWidth=fb.fPanelWidth=w; fb.fHeight=fb.fPanelHeight=h; fb.fRowBytes=w*4;
    uint8_t swap[SWAP_SIZE]{};
    auto word=[&](int off,uint32_t v){memcpy(swap+off,&v,4);};
    auto rect=[&](unsigned l,int x,int y,int width,int height){int r[4]={x,y,width,height};memcpy(swap+SWAP_DEST(l),r,16);};
    uint32_t mask=0; MiniIOSurface *recorded=nullptr; bool cleared=false;
    auto present=[&](uint32_t bits,uint32_t clear=0u){
        MiniIOSurface *surfs[4]={bits&1u?&control:nullptr,bits&2u?&over:nullptr,bits&4u?&video:nullptr,nullptr};
        for(unsigned i=0;i<4;i++) word(SWAP_SURFACE(i),surfs[i]?i+1:0);
        word(SWAP_LAYERS_CLEARED,clear); recorded=nullptr;
        fb.showLayers(swap,surfs,bits,false,&mask,&recorded,&cleared,nullptr);
        assert(mask==bits);
    };
    rect(2,0,0,w,64); present(6);
    assert(fb.fVideoRows==64 && fb.fVideoCapacity==w*1024);
    rect(2,2,0,3,h); rect(0,3,3,1,1); present(7);
    assert(fb.fVideoCapacity==w*h && fb.fVideoRows==h && recorded==&control);
    assert(panel[3+3*w]==hud[0] && panel[2+3*w]==0xffffffffu && panel[0]==0 && panel[5+w]==0);
    uint64_t stored=fb.fVideoAtUs; clock_us+=230000; present(3);
    assert(fb.fVideoAtUs==stored && panel[3+w]==0xffffffffu && panel[3+3*w]==hud[0]);
    clock_us+=70001; present(2); assert(!fb.fVideoAtUs && fb.singles==1);
    present(6); present(2,4); assert(!fb.fVideoAtUs && fb.singles==2);
    present(6); present(1); assert(!fb.fVideoAtUs);
    rect(2,0,0,w,h); present(6); assert(panel.front()==0xffffffffu && panel.back()==0xffffffffu);
    /* A bad video must not retain the old cached underlay. */
    unsigned nSingles=fb.singles;
    video.info.allocSize=3; present(6); assert(!fb.fVideoAtUs && fb.singles==nSingles+1); video.info.allocSize=6;
    IOMobileFramebuffer fresh{}; fresh.fWidth=fresh.fPanelWidth=w; fresh.fHeight=fresh.fPanelHeight=h;
    fresh.fBase=fb.fBase; fresh.fRowBytes=4*w;
    MiniIOSurface *ss[]={nullptr,&over,&video,nullptr}; word(SWAP_SURFACE(0),0);
    fail_alloc=true; unsigned prev=allocations;
    for(int n=0;n<3;n++) fresh.showLayers(swap,ss,6,false,&mask,&recorded,&cleared,nullptr);
    assert(!fresh.fVideoAtUs && allocations==prev+1 && panel.back()==0xffffffffu);
    fail_alloc=false; clock_us+=1000001; fresh.showLayers(swap,ss,6,false,&mask,&recorded,&cleared,nullptr);
    assert(fresh.fVideoAtUs && fresh.fVideoCapacity==w*h);
    puts("PASS: Safari showLayers small/full/pillarbox/HUD gap+expiry+clear, invalid YUV, allocation failure/recovery");
}
