#include <metal_stdlib>
using namespace metal;
// Same fullscreen triangle + integer texture read as tools/tests/metal-format94-native.m.
vertex float4 display_diag_full(uint vid [[vertex_id]]) {
    const float2 p[3] = {float2(-1,-1),float2(3,-1),float2(-1,3)};
    return float4(p[vid],0,1);
}
fragment float4 display_diag_read(float4 p [[position]], texture2d<float> t [[texture(0)]]) {
    return t.read(uint2(p.xy));
}