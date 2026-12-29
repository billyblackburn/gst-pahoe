// Example custom Slang shader for gst-pahoe (RGBA / BGRA ABI).
// Applies warm/cool color grade + radial vignette using push constants.

[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;

struct Params {
    uint width;
    uint height;
    uint frame;
    float time_sec;
    float p0; // strength (0..1)
    float p1; // vignette radius bias
    float p2; // contrast bias
    float p3; // warmth bias
};
[[vk::push_constant]] ConstantBuffer<Params> pc;

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float2 uv = (float2(tid.xy) + 0.5) / float2(pc.width, pc.height);
    float4 c = src.SampleLevel(samp, uv, 0);

    float2 d = (uv - 0.5) * 2.0;
    float dist = length(d);
    float vig = clamp(1.0 - smoothstep(0.45 + pc.p1, 1.35 + pc.p1, dist), 0.15, 1.0);

    float contrast = max(1.0 + pc.p2, 0.0);
    float3 rgb = (c.rgb - 0.5) * contrast + 0.5;
    rgb *= float3(1.0 + 0.15 * pc.p3, 1.0, 1.0 - 0.15 * pc.p3);
    rgb = clamp(rgb * vig, 0.0, 1.0);

    dst[tid.xy] = float4(lerp(c.rgb, rgb, clamp(pc.p0, 0.0, 1.0)), c.a);
}
