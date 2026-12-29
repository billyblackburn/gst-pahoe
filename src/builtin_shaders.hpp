#pragma once

#include <cstdint>
#include <string_view>

namespace gst_pahoe {

/* Shared 32-byte push constant ABI for all built-in and custom Slang shaders. */
struct FilterParams {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frame = 0;
    float time_sec = 0.0f;
    float p0 = 1.0f; /* strength */
    float p1 = 0.0f; /* param1 */
    float p2 = 0.0f; /* param2 */
    float p3 = 0.0f; /* param3 */
};
static_assert(sizeof(FilterParams) == 32, "FilterParams must be 32 bytes");

/* --------------------------------------------------------------------------
 * RGBA / BGRA ABI:
 *   binding(0,0) Texture2D<float4>   src
 *   binding(1,0) SamplerState        samp
 *   binding(2,0) RWTexture2D<float4> dst
 *   push_constant ConstantBuffer<Params> pc
 *
 * Note: Vulkan VK_FORMAT_B8G8R8A8_UNORM handles channel swizzling so .rgb
 * is always logical RGB for both RGBA and BGRA.
 * -------------------------------------------------------------------------- */
inline constexpr std::string_view kRgbaPassthrough = R"slang(
[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    dst[tid.xy] = src.Load(int3(int(tid.x), int(tid.y), 0));
}
)slang";

inline constexpr std::string_view kRgbaInvert = R"slang(
[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float4 c = src.Load(int3(int(tid.x), int(tid.y), 0));
    float s = clamp(pc.p0, 0.0, 1.0);
    dst[tid.xy] = float4(lerp(c.rgb, 1.0 - c.rgb, s), c.a);
}
)slang";

inline constexpr std::string_view kRgbaGrayscale = R"slang(
[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float4 c = src.Load(int3(int(tid.x), int(tid.y), 0));
    float y = dot(c.rgb, float3(0.2126, 0.7152, 0.0722));
    float s = clamp(pc.p0, 0.0, 1.0);
    dst[tid.xy] = float4(lerp(c.rgb, float3(y, y, y), s), c.a);
}
)slang";

inline constexpr std::string_view kRgbaSobel = R"slang(
[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

float luma709(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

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
    float mag = clamp(sqrt(gx * gx + gy * gy), 0.0, 1.0);
    float4 c = src.Load(int3(int(tid.x), int(tid.y), 0));
    float s = clamp(pc.p0, 0.0, 1.0);
    dst[tid.xy] = float4(lerp(c.rgb, float3(mag, mag, mag), s), c.a);
}
)slang";

inline constexpr std::string_view kRgbaGrade = R"slang(
[[vk::binding(0, 0)]] Texture2D<float4> src;
[[vk::binding(1, 0)]] SamplerState samp;
[[vk::binding(2, 0)]] RWTexture2D<float4> dst;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.width || tid.y >= pc.height) return;
    float4 c = src.Load(int3(int(tid.x), int(tid.y), 0));
    float3 rgb = (c.rgb - 0.5) * max(1.0 + pc.p2, 0.0) + 0.5 + pc.p1;
    float l = dot(rgb, float3(0.2126, 0.7152, 0.0722));
    rgb = lerp(float3(l, l, l), rgb, max(1.0 + pc.p3, 0.0));
    rgb = clamp(rgb, 0.0, 1.0);
    float s = clamp(pc.p0, 0.0, 1.0);
    dst[tid.xy] = float4(lerp(c.rgb, rgb, s), c.a);
}
)slang";

/* --------------------------------------------------------------------------
 * NV12 ABI:
 *   binding(0,0) Texture2D<float>           y_in   (plane 0)
 *   binding(1,0) Texture2D<float2>          uv_in  (plane 1)
 *   binding(2,0) SamplerState               samp
 *   binding(3,0) RWStructuredBuffer<uint>   y_out  (4 horizontal Y bytes/uint)
 *   binding(4,0) RWStructuredBuffer<uint>   uv_out (2 UV pairs = 4 bytes/uint)
 *   push_constant ConstantBuffer<Params> pc
 *
 * Requires even width and height (and handles width % 4 == 2 cleanly by
 * masking unused upper bytes in the trailing word).
 * -------------------------------------------------------------------------- */
inline constexpr std::string_view kNv12Passthrough = R"slang(
[[vk::binding(0, 0)]] Texture2D<float> y_in;
[[vk::binding(1, 0)]] Texture2D<float2> uv_in;
[[vk::binding(2, 0)]] SamplerState samp;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> y_out;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> uv_out;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

uint quant8(float v) { return uint(clamp(floor(v * 255.0 + 0.5), 0.0, 255.0)); }

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint row_bytes = pc.width;
    uint words_x = (row_bytes + 3u) / 4u;
    if (tid.x < words_x && tid.y < pc.height) {
        uint x0 = tid.x * 4u;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x0 + k;
            if (px < pc.width) {
                float y = y_in.Load(int3(int(px), int(tid.y), 0));
                packed |= quant8(y) << (k * 8u);
            }
        }
        y_out[tid.y * words_x + tid.x] = packed;
    }
    uint uv_h = pc.height / 2u;
    uint uv_w = pc.width / 2u;
    if (tid.x < words_x && tid.y < uv_h) {
        uint c0 = tid.x * 2u;
        uint packed = 0u;
        for (uint k = 0u; k < 2u; ++k) {
            uint cx = c0 + k;
            if (cx < uv_w) {
                float2 uv = uv_in.Load(int3(int(cx), int(tid.y), 0));
                packed |= (quant8(uv.x) << (k * 16u)) | (quant8(uv.y) << (k * 16u + 8u));
            }
        }
        uv_out[tid.y * words_x + tid.x] = packed;
    }
}
)slang";

inline constexpr std::string_view kNv12Invert = R"slang(
[[vk::binding(0, 0)]] Texture2D<float> y_in;
[[vk::binding(1, 0)]] Texture2D<float2> uv_in;
[[vk::binding(2, 0)]] SamplerState samp;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> y_out;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> uv_out;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

uint quant8(float v) { return uint(clamp(floor(v * 255.0 + 0.5), 0.0, 255.0)); }

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    float s = clamp(pc.p0, 0.0, 1.0);
    uint words_x = (pc.width + 3u) / 4u;
    if (tid.x < words_x && tid.y < pc.height) {
        uint x0 = tid.x * 4u;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x0 + k;
            if (px < pc.width) {
                float y = y_in.Load(int3(int(px), int(tid.y), 0));
                float oy = lerp(y, 1.0 - y, s);
                packed |= quant8(oy) << (k * 8u);
            }
        }
        y_out[tid.y * words_x + tid.x] = packed;
    }
    uint uv_h = pc.height / 2u;
    uint uv_w = pc.width / 2u;
    if (tid.x < words_x && tid.y < uv_h) {
        uint c0 = tid.x * 2u;
        uint packed = 0u;
        for (uint k = 0u; k < 2u; ++k) {
            uint cx = c0 + k;
            if (cx < uv_w) {
                float2 uv = uv_in.Load(int3(int(cx), int(tid.y), 0));
                float2 ouv = lerp(uv, 1.0 - uv, s);
                packed |= (quant8(ouv.x) << (k * 16u)) | (quant8(ouv.y) << (k * 16u + 8u));
            }
        }
        uv_out[tid.y * words_x + tid.x] = packed;
    }
}
)slang";

inline constexpr std::string_view kNv12Grayscale = R"slang(
[[vk::binding(0, 0)]] Texture2D<float> y_in;
[[vk::binding(1, 0)]] Texture2D<float2> uv_in;
[[vk::binding(2, 0)]] SamplerState samp;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> y_out;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> uv_out;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

uint quant8(float v) { return uint(clamp(floor(v * 255.0 + 0.5), 0.0, 255.0)); }

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    float s = clamp(pc.p0, 0.0, 1.0);
    uint words_x = (pc.width + 3u) / 4u;
    if (tid.x < words_x && tid.y < pc.height) {
        uint x0 = tid.x * 4u;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x0 + k;
            if (px < pc.width) {
                float y = y_in.Load(int3(int(px), int(tid.y), 0));
                packed |= quant8(y) << (k * 8u);
            }
        }
        y_out[tid.y * words_x + tid.x] = packed;
    }
    uint uv_h = pc.height / 2u;
    uint uv_w = pc.width / 2u;
    float2 neutral = float2(128.0 / 255.0, 128.0 / 255.0);
    if (tid.x < words_x && tid.y < uv_h) {
        uint c0 = tid.x * 2u;
        uint packed = 0u;
        for (uint k = 0u; k < 2u; ++k) {
            uint cx = c0 + k;
            if (cx < uv_w) {
                float2 uv = uv_in.Load(int3(int(cx), int(tid.y), 0));
                float2 ouv = lerp(uv, neutral, s);
                packed |= (quant8(ouv.x) << (k * 16u)) | (quant8(ouv.y) << (k * 16u + 8u));
            }
        }
        uv_out[tid.y * words_x + tid.x] = packed;
    }
}
)slang";

inline constexpr std::string_view kNv12Sobel = R"slang(
[[vk::binding(0, 0)]] Texture2D<float> y_in;
[[vk::binding(1, 0)]] Texture2D<float2> uv_in;
[[vk::binding(2, 0)]] SamplerState samp;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> y_out;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> uv_out;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

uint quant8(float v) { return uint(clamp(floor(v * 255.0 + 0.5), 0.0, 255.0)); }

float sobel_y(uint px, uint py) {
    float2 inv = 1.0 / float2(pc.width, pc.height);
    float2 uv = (float2(px, py) + 0.5) * inv;
    float tl = y_in.SampleLevel(samp, uv + float2(-inv.x, -inv.y), 0);
    float tc = y_in.SampleLevel(samp, uv + float2( 0.0,   -inv.y), 0);
    float tr = y_in.SampleLevel(samp, uv + float2( inv.x, -inv.y), 0);
    float ml = y_in.SampleLevel(samp, uv + float2(-inv.x,  0.0  ), 0);
    float mr = y_in.SampleLevel(samp, uv + float2( inv.x,  0.0  ), 0);
    float bl = y_in.SampleLevel(samp, uv + float2(-inv.x,  inv.y), 0);
    float bc = y_in.SampleLevel(samp, uv + float2( 0.0,    inv.y), 0);
    float br = y_in.SampleLevel(samp, uv + float2( inv.x,  inv.y), 0);
    float gx = -tl - 2.0 * ml - bl + tr + 2.0 * mr + br;
    float gy = -tl - 2.0 * tc - tr + bl + 2.0 * bc + br;
    return clamp(sqrt(gx * gx + gy * gy), 0.0, 1.0);
}

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    float s = clamp(pc.p0, 0.0, 1.0);
    uint words_x = (pc.width + 3u) / 4u;
    if (tid.x < words_x && tid.y < pc.height) {
        uint x0 = tid.x * 4u;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x0 + k;
            if (px < pc.width) {
                float y = y_in.Load(int3(int(px), int(tid.y), 0));
                float oy = lerp(y, sobel_y(px, tid.y), s);
                packed |= quant8(oy) << (k * 8u);
            }
        }
        y_out[tid.y * words_x + tid.x] = packed;
    }
    uint uv_h = pc.height / 2u;
    uint uv_w = pc.width / 2u;
    float2 neutral = float2(128.0 / 255.0, 128.0 / 255.0);
    if (tid.x < words_x && tid.y < uv_h) {
        uint c0 = tid.x * 2u;
        uint packed = 0u;
        for (uint k = 0u; k < 2u; ++k) {
            uint cx = c0 + k;
            if (cx < uv_w) {
                float2 uv = uv_in.Load(int3(int(cx), int(tid.y), 0));
                float2 ouv = lerp(uv, neutral, s);
                packed |= (quant8(ouv.x) << (k * 16u)) | (quant8(ouv.y) << (k * 16u + 8u));
            }
        }
        uv_out[tid.y * words_x + tid.x] = packed;
    }
}
)slang";

inline constexpr std::string_view kNv12Grade = R"slang(
[[vk::binding(0, 0)]] Texture2D<float> y_in;
[[vk::binding(1, 0)]] Texture2D<float2> uv_in;
[[vk::binding(2, 0)]] SamplerState samp;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> y_out;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> uv_out;
struct Params { uint width; uint height; uint frame; float time_sec; float p0; float p1; float p2; float p3; };
[[vk::push_constant]] ConstantBuffer<Params> pc;

uint quant8(float v) { return uint(clamp(floor(v * 255.0 + 0.5), 0.0, 255.0)); }

[shader("compute")] [numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    float s = clamp(pc.p0, 0.0, 1.0);
    float contrast = max(1.0 + pc.p2, 0.0);
    float sat = max(1.0 + pc.p3, 0.0);
    uint words_x = (pc.width + 3u) / 4u;
    if (tid.x < words_x && tid.y < pc.height) {
        uint x0 = tid.x * 4u;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x0 + k;
            if (px < pc.width) {
                float y = y_in.Load(int3(int(px), int(tid.y), 0));
                float gy = clamp((y - 0.5) * contrast + 0.5 + pc.p1, 0.0, 1.0);
                packed |= quant8(lerp(y, gy, s)) << (k * 8u);
            }
        }
        y_out[tid.y * words_x + tid.x] = packed;
    }
    uint uv_h = pc.height / 2u;
    uint uv_w = pc.width / 2u;
    float2 neutral = float2(128.0 / 255.0, 128.0 / 255.0);
    if (tid.x < words_x && tid.y < uv_h) {
        uint c0 = tid.x * 2u;
        uint packed = 0u;
        for (uint k = 0u; k < 2u; ++k) {
            uint cx = c0 + k;
            if (cx < uv_w) {
                float2 uv = uv_in.Load(int3(int(cx), int(tid.y), 0));
                float2 guv = clamp((uv - neutral) * sat + neutral, 0.0, 1.0);
                packed |= (quant8(lerp(uv.x, guv.x, s)) << (k * 16u)) |
                          (quant8(lerp(uv.y, guv.y, s)) << (k * 16u + 8u));
            }
        }
        uv_out[tid.y * words_x + tid.x] = packed;
    }
}
)slang";

inline std::string_view lookup_builtin_shader(std::string_view effect, bool is_nv12) {
    if (is_nv12) {
        if (effect == "passthrough" || effect.empty()) return kNv12Passthrough;
        if (effect == "invert") return kNv12Invert;
        if (effect == "grayscale") return kNv12Grayscale;
        if (effect == "sobel") return kNv12Sobel;
        if (effect == "grade") return kNv12Grade;
        return {};
    }
    if (effect == "passthrough" || effect.empty()) return kRgbaPassthrough;
    if (effect == "invert") return kRgbaInvert;
    if (effect == "grayscale") return kRgbaGrayscale;
    if (effect == "sobel") return kRgbaSobel;
    if (effect == "grade") return kRgbaGrade;
    return {};
}

} // namespace gst_pahoe
