// Neon contour filter example for gst-pahoe (RGBA / BGRA ABI).
// Keeps the source colors and overlays soft, palette-cycling edge glow.
// Run with:
//   pahoefilter shader-file=shaders/neon_edges.slang strength=1.0 param1=0.35 param2=0.5

[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;

struct Params {
    uint width;
    uint height;
    uint frame;
    float time_sec;
    float p0; // strength
    float p1; // edge threshold
    float p2; // glow gain
    float p3; // phase offset (optional)
};
[[vk::push_constant]] ConstantBuffer<Params> pc;

float luma709(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

float3 pal(float t, float p) {
    float w0 = pow(0.5f + 0.5f * cos(p), 2.0f);
    float w1 = pow(0.5f + 0.5f * cos(p - 2.0944f), 2.0f);
    float w2 = pow(0.5f + 0.5f * cos(p - 4.1888f), 2.0f);
    float inv = 1.0f / max(w0 + w1 + w2, 1e-5f);
    float3 c0 = float3(0.04f, 0.85f, 1.00f);
    float3 c1 = float3(1.00f, 0.68f, 0.16f);
    float3 c2 = float3(1.00f, 0.25f, 0.62f);
    float3 c3 = float3(0.45f, 0.42f, 1.00f);
    float3 c4 = float3(0.12f, 0.95f, 0.68f);
    float3 c5 = float3(1.00f, 0.86f, 0.34f);
    float3 a = (w0 * c0 + w1 * c2 + w2 * c4) * inv;
    float3 b = (w0 * c1 + w1 * c3 + w2 * c5) * inv;
    t = saturate(t);
    if (t < 0.45f) return lerp(a * 0.55f, a, t / 0.45f);
    if (t < 0.78f) return lerp(a, b, (t - 0.45f) / 0.33f);
    return lerp(b, float3(1.0f, 0.97f, 0.88f), (t - 0.78f) / 0.22f);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float2 inv = 1.0 / float2(pc.width, pc.height);
    float2 uv = (float2(tid.xy) + 0.5f) * inv;
    float2 px = inv * 1.25f;

    float3 c0 = src.SampleLevel(samp, uv, 0).rgb;
    float v = luma709(c0);

    float tl = luma709(src.SampleLevel(samp, uv + float2(-px.x, -px.y), 0).rgb);
    float tc = luma709(src.SampleLevel(samp, uv + float2( 0.0f, -px.y), 0).rgb);
    float tr = luma709(src.SampleLevel(samp, uv + float2( px.x, -px.y), 0).rgb);
    float ml = luma709(src.SampleLevel(samp, uv + float2(-px.x,  0.0f), 0).rgb);
    float mr = luma709(src.SampleLevel(samp, uv + float2( px.x,  0.0f), 0).rgb);
    float bl = luma709(src.SampleLevel(samp, uv + float2(-px.x,  px.y), 0).rgb);
    float bc = luma709(src.SampleLevel(samp, uv + float2( 0.0f,  px.y), 0).rgb);
    float br = luma709(src.SampleLevel(samp, uv + float2( px.x,  px.y), 0).rgb);

    float gx = -tl - 2.0f * ml - bl + tr + 2.0f * mr + br;
    float gy = -tl - 2.0f * tc - tr + bl + 2.0f * bc + br;
    float edge = sqrt(gx * gx + gy * gy);
    // Soft-threshold the edge map so low-level codec/luma steps stay quiet.
    float th = 0.06f + 0.22f * pc.p1;
    float e = smoothstep(th, 0.55f, edge);
    e = saturate(e * (1.15f + 0.55f * pc.p0) + smoothstep(0.35f, 1.1f, edge) * 0.35f * pc.p2);

    float phase = pc.time_sec * 0.32f + pc.p3;
    float3 tint = pal(0.42f + v * 0.45f + uv.x * 0.12f + e * 0.18f, phase);
    float3 tint2 = pal(0.78f + v * 0.25f - uv.y * 0.10f, phase + 1.2f);

    // Keep the source color rich and legible, then add neon contour glow on top.
    float3 col = c0 * (0.56f + 0.10f * v);
    col += tint * e * (0.65f + 1.05f * pc.p2);
    col += tint2 * smoothstep(0.20f, 0.85f, edge) * 0.75f * pc.p2;
    float core = pow(saturate(e), 4.0f);
    col += float3(1.0f, 0.96f, 0.88f) * core * 0.55f;

    // Subtle vignette and a dark top band for the title/code overlay.
    float2 q = uv - 0.5f;
    col *= lerp(0.74f, 1.0f, saturate(1.0f - dot(q, q) * 1.15f));
    col *= lerp(0.32f, 1.0f, smoothstep(0.14f, 0.24f, uv.y));
    dst[tid.xy] = float4(saturate(col), 1.0f);
}
