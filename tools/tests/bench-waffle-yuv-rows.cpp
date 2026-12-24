/* Host comparison of the actual framebuffer implementation, not a device FPS claim.
 * clang++ -O2 -std=c++17 -I xnu/files/iokit/Kernel tools/tests/bench-waffle-yuv-rows.cpp -o /tmp/yuv-rows
 * /tmp/yuv-rows
 */
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>
#define MINI_FB_YUV_HOST_TEST 1
#include "MiniFramebufferYuv.inc"

int main() {
    // Each mode executes the same input and output. Median of alternating measurements,
    // including all conversion + row copy work but excluding allocation and initialization.
    auto bench=[](uint32_t sw,uint32_t sh,uint32_t dw,uint32_t dh) {
        std::vector<uint8_t> y(sw*sh),uv(sw*sh/2), original(dw*dh*4), optimized(dw*dh*4);
        std::vector<uint32_t> cols(dw);
        uint32_t seed=1234;
        auto rnd=[&](){seed=seed*1664525u+1013904223u;return (uint8_t)(seed>>24);};
        for(auto &px:y) px=rnd();
        for(auto &px:uv) px=rnd();
        fb_yuv420_plane_view v={y.data(),uv.data(),sw,sh,sw,sw/2,sh/2,sw,false,1};
        auto run=[&](bool reuse) {
            uint8_t *dest=(reuse? optimized: original).data();
            auto start=std::chrono::steady_clock::now();
            for(int j=0;j<16;++j) {
                assert(fbDrawYuv420Rect(dest,dw,dh,dw*4,&v,0,0,sw,sh,0,0,dw,dh,cols.data(),reuse));
                // Compiler barrier between frames, just as submission of each frame is observable.
                asm volatile("" : : "r"(dest) : "memory");
            }
            return std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()/16;
        };
        // Warm both paths and check actual results before timing.
        run(false);run(true);assert(original==optimized);
        std::vector<double> a,b;
        for(int i=0;i<7;++i) {
            if(i%2==0){ a.push_back(run(false)); b.push_back(run(true)); }
            else { b.push_back(run(true)); a.push_back(run(false)); }
        }
        assert(original==optimized);
        std::sort(a.begin(),a.end());std::sort(b.begin(),b.end());
        printf("%ux%u -> %ux%u: %.3f ms baseline, %.3f ms cached row reuse, %.2fx (exact pixel match)\n",
               sw,sh,dw,dh,a[3],b[3],a[3]/b[3]);
    };
    bench(1280,720,1440,810);
    bench(1280,720,1440,3168);
    bench(1920,1080,1440,810);
    bench(1440,810,1440,810);
}
