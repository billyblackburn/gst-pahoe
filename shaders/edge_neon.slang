// Example custom Slang shader for gst-pahoe (RGBA / BGRA ABI).
// Run with:
//   gst-launch-1.0 videotestsrc ! video/x-raw,format=RGBA ! \
//     pahoefilter shader-file=shaders/edge_neon.slang strength=1.0 ! ...

[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;

struct Params {
    uint width;
    uint height;
    uint frame;
    float time_sec;
    float p0; // strength (0..1)
    float p1; // edge threshold
    float p2; // glow boost
    float p3; // unused
};
[[vk::push_constant]] ConstantBuffer<Params> pc;

float luma709(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float2 inv = 1.0 / float2(pc.width, pc.height);
    float2 uv = (float2(tid.xy) + 0.5) * inv;

    float tl = luma709(src.SampleLevel(samp, uv + float2(-inv.x, -inv.y), 0).rgb);
    float tc = luma709(src.SampleLevel(samp, uv + float2( 0.0,   -inv.y), 0).rgb);
    float tr = luma709(src.SampleLevel(samp, uv + float2( inv.x, -inv.y), 0).rgb);
    float ml = luma709(src.SampleLevel(samp, uv + float2(-inv.x,  0.0  ), 0).rgb);
    float mr = luma709(src.SampleLevel(samp, uv + float2( inv.x,  0.0  ), 0).rgb);
    float bl = luma709(src.SampleLevel(samp, uv + float2(-inv.x,  inv.y), 0).rgb);
    float bc = luma709(src.SampleLevel(samp, uv + float2( 0.0,    inv.y), 0).rgb);
    float br = luma709(src.SampleLevel(samp, uv + float2( inv.x,  inv.y), 0).rgb);

    float gx = -tl - 2.0 * ml - bl + tr + 2.0 * mr + br;
    float gy = -tl - 2.0 * tc - tr + bl + 2.0 * bc + br;
    float edge = clamp(sqrt(gx * gx + gy * gy) * (1.5 + pc.p2), 0.0, 1.0);
    edge = max(edge - pc.p1, 0.0);

    float hue_mix = 0.5 + 0.5 * sin(pc.time_sec * 1.5 + uv.x * 4.0);
    float3 neon_color = lerp(float3(0.05, 0.85, 1.0), float3(1.0, 0.35, 0.1), hue_mix);

    float4 base = src.Load(int3(tid.xy, 0));
    float3 styled = base.rgb * 0.25 + neon_color * edge;
    dst[tid.xy] = float4(lerp(base.rgb, clamp(styled, 0.0, 1.0), clamp(pc.p0, 0.0, 1.0)), base.a);
}
