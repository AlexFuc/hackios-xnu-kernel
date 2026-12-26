#!/usr/bin/env python3
"""Independent small-pixel geometry goldens for normal software L10R scanout."""
from pathlib import Path
import importlib.util

BASE = Path(__file__).with_name("test-fb-flip-rows.py")
spec = importlib.util.spec_from_file_location("fb_fixture", BASE)
fb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fb)
GOLDEN = r"""
static uint32_t l10(unsigned r,unsigned g,unsigned b) {
    return (3u<<30)|(r<<20)|(g<<10)|b;
}
static std::vector<uint32_t> draw(std::vector<uint32_t> &pixels,
    uint32_t sw,uint32_t sh,uint32_t pw,uint32_t ph,
    uint32_t logicalW,uint32_t logicalH,uint32_t format,
    const int32_t src[4],const int32_t dst[4],bool filter) {
    flip.ready=false; gRows=0; gFilter=filter?1:0; gMockDpuCapable=false;
    IOMobileFramebuffer f;
    f.fWidth=logicalW; f.fHeight=logicalH;
    f.fPanelWidth=pw; f.fPanelHeight=ph; f.fRowBytes=pw*4;
    std::vector<uint32_t> panel(pw*ph,0x12345678),cols(pw);
    std::vector<uint16_t> weights(pw);
    f.fBase=(uint8_t *)panel.data();f.fColumn=cols.data();f.fColumnWeight=weights.data();
    MiniIOSurface s={{sw,sh,sw*4,format},(uint8_t *)pixels.data()};
    f.drawLayer(&s,src,dst);
    assert(gMockDpuFrames==0);
    free(f.fBlendRow);free(f.fRowHash);free(f.fRowChanged);
    return panel;
}
static void assert_pixels(const std::vector<uint32_t> &got,
    const std::vector<uint32_t> &expected,uint32_t w,const char *label) {
    assert(got.size()==expected.size());
    for(size_t i=0;i<got.size();++i){
        if(got[i]!=expected[i]){
            fprintf(stderr,"%s pixel %zu,%zu expected %#08x got %#08x\n",
                label,i%w,i/w,expected[i],got[i]);
            exit(1);
        }
    }
}
int main(void) {
    const uint32_t r=0xffff0000u,g=0xff00ff00u,b=0xff0000ffu,w=0xffffffffu;
    const uint32_t L=FOURCC('l','1','0','r'), B=FOURCC('B','G','R','A');
    std::vector<uint32_t> src={l10(1023,0,0),l10(0,1023,0),l10(0,0,1023),l10(1023,1023,1023)};
    const int32_t box[4]={0,0,2,2};
    const std::vector<uint32_t> expected={r,r,g,g,r,r,g,g,b,b,w,w,b,b,w,w};
    auto nearest=draw(src,2,2,4,4,2,2,L,box,box,false);
    assert_pixels(nearest,expected,4,"l10r nearest");
    auto with_filter=draw(src,2,2,4,4,2,2,L,box,box,true);
    assert_pixels(with_filter,expected,4,"l10r filter-requested software fallback");
    // Transpose of source must transpose rendered pixels, not bias one axis.
    std::swap(src[1],src[2]);
    auto from_transpose=draw(src,2,2,4,4,2,2,L,box,box,true);
    for(unsigned y=0;y<4;++y) for(unsigned x=0;x<4;++x)
        assert(from_transpose[y*4+x]==expected[x*4+y]);
    // Nonzero crop and clipped destination from a padded view.
    std::vector<uint32_t> padded(16,l10(500,500,500));
    padded[5]=l10(1023,0,0); padded[6]=l10(0,1023,0);
    padded[9]=l10(0,0,1023); padded[10]=l10(1023,1023,1023);
    const int32_t crop[4]={1,1,2,2}, clip[4]={-1,0,2,2};
    auto cropped=draw(padded,4,4,8,8,4,4,L,crop,clip,true);
    // Source 2x2 -> panel 4x4, left half outside the panel.
    std::vector<uint32_t> cropped_expected(64,0u);
    for(unsigned y=0;y<4;++y) for(unsigned x=0;x<2;++x)
        cropped_expected[y*8+x]=y<2?g:w;
    assert_pixels(cropped,cropped_expected,8,"l10r offset crop and clipping");
    // Existing BGRA filter remains actual bilinear (no precision downgrade).
    std::vector<uint32_t> gray={0xff000000u,w,0xff000000u,w};
    auto filtered=draw(gray,2,2,4,4,2,2,B,box,box,true);
    std::vector<uint32_t> gray_expected;
    for(unsigned y=0;y<4;++y){
        for(auto v:{0xff000000u,0xff3f3f3fu,0xffbfbfbfu,w}) gray_expected.push_back(v);
    }
    assert_pixels(filtered,gray_expected,4,"BGRA unchanged bilinear");
    puts("PASS: l10r ordinary software nearest geometry, transpose/crop/clipping; BGRA bilinear retained");
    return 0;
}
"""
# Only the ordinary framebuffer row fixture is compiled/executed.
fb.FB_HARNESS = fb.FB_HARNESS.split("int main(void) {",1)[0] + GOLDEN
r = fb.run_fb_case(fb.ROWS_INC.read_text(), fb.extract_dpu_copy_rows(fb.DPU_SCALE_INC.read_text()))
print(r.stdout,end="")
print(r.stderr,end="")
raise SystemExit(r.returncode)
