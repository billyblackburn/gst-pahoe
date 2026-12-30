# gst-pahoe

GStreamer 1.24+ Vulkan + Slang video filter plugin (`pahoefilter`) built on the [`pahoehoe`](https://github.com/billyblackburn/pahoehoe) C++20 SDK (`<pahoe/pahoe.hpp>`).

Supports both **SystemMemory** (`RGBA`, `BGRA`, `NV12`) and **zero-copy Linux `memory:DMABuf` (`DMA_DRM` + DRM format modifiers)** pipelines, with built-in GPU effects and live custom `.slang` compute shaders.

## Build

Requires GStreamer 1.24+ dev packages (`gstreamer-1.0`, `gstreamer-base-1.0`, `gstreamer-video-1.0`, `gstreamer-allocators-1.0`, plus `gstreamer-app-1.0` for tests) and either an installed `pahoehoe` C/C++ SDK (`find_package(pahoe)`) or a sibling checkout at `../pahoehoe`.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Quick usage

```bash
export GST_PLUGIN_PATH="$PWD/build"
gst-inspect-1.0 pahoefilter

# Built-in effect (SystemMemory)
gst-launch-1.0 videotestsrc num-buffers=30 ! video/x-raw,format=RGBA ! \
  pahoefilter effect=sobel strength=1.0 ! fakesink

# Chained zero-copy DMA-BUF (RGBA or multi-plane NV12 on DRM-modifier-capable GPUs)
gst-launch-1.0 videotestsrc num-buffers=30 ! video/x-raw,format=NV12,width=640,height=480 ! \
  pahoefilter effect=invert ! \
  'video/x-raw(memory:DMABuf),format=DMA_DRM' ! \
  pahoefilter effect=grayscale ! fakesink

# Custom Slang shader
gst-launch-1.0 videotestsrc num-buffers=30 ! video/x-raw,format=RGBA ! \
  pahoefilter shader-file=shaders/edge_neon.slang strength=1.0 ! fakesink
```

## Properties

| Property | Type | Default | Description |
| --- | --- | --- | --- |
| `effect` | string | `"passthrough"` | `passthrough`, `invert`, `grayscale`, `sobel`, or `grade` |
| `shader` | string | `""` | Inline Slang compute shader source (overrides `effect`) |
| `shader-file` | string | `""` | Path to a `.slang` shader file (overrides `effect`) |
| `entry` | string | `"main"` | Entry point name for custom shaders |
| `device-index` | int | `0` | Vulkan physical device index |
| `strength` | float | `1.0` | Push constant `p0` |
| `param1` / `param2` / `param3` | float | `0.0` | Push constants `p1` / `p2` / `p3` |
| `frames-processed` | uint64 | *(ro)* | Frames dispatched on Vulkan |
| `dmabuf-imports` | uint64 | *(ro)* | Input frames imported zero-copy via DMA-BUF |
| `dmabuf-exports` | uint64 | *(ro)* | Output frames exported zero-copy via DMA-BUF |
| `device-name` | string | *(ro)* | Active Vulkan device name |

## Custom Slang shader ABI

Shared 32-byte push constant block:

```slang
struct Params {
    uint width;
    uint height;
    uint frame;
    float time_sec;
    float p0; // strength
    float p1; // param1
    float p2; // param2
    float p3; // param3
};
[[vk::push_constant]] ConstantBuffer<Params> pc;
```

- **RGBA / BGRA (`[numthreads(8, 8, 1)]`):**
  - `[[vk::binding(0, 0)]] Texture2D<float4> src;`
  - `[[vk::binding(1, 0)]] SamplerState samp;`
  - `[[vk::binding(2, 0)]] RWTexture2D<float4> dst;`
- **NV12 (`[numthreads(8, 8, 1)]`, width divisible by 4, even height):**
  - `[[vk::binding(0, 0)]] Texture2D<float> y_in;` (plane 0)
  - `[[vk::binding(1, 0)]] Texture2D<float2> uv_in;` (plane 1)
  - `[[vk::binding(2, 0)]] SamplerState samp;`
  - `[[vk::binding(3, 0)]] RWStructuredBuffer<uint> y_out;` (4 Y bytes/uint)
  - `[[vk::binding(4, 0)]] RWStructuredBuffer<uint> uv_out;` (2 UV pairs/uint)

See [`shaders/edge_neon.slang`](shaders/edge_neon.slang), [`shaders/vignette_grade.slang`](shaders/vignette_grade.slang),
and [`shaders/neon_edges.slang`](shaders/neon_edges.slang).

## Clip filter demo

[`examples/filter_clip.sh`](examples/filter_clip.sh) runs a 1920x1080@60 clip through the custom
`neon_edges.slang` shader, hands the frames to a chained `pahoefilter effect=grade` pass over
zero-copy DMA-BUF, and encodes the result with FFmpeg's Vulkan H.264 encoder:

```bash
GST_LAUNCH=gst-launch-1.0 FFMPEG=ffmpeg examples/filter_clip.sh input.mp4 output.mp4
```

Equivalent pure-GStreamer pipeline (shown in the Demo 2 code-card video):

```bash
gst-launch-1.0 -q \
  filesrc location=wave.mp4 ! decodebin ! \
  videoconvert ! video/x-raw,format=RGBA ! \
  pahoefilter shader-file=shaders/neon_edges.slang \
      strength=1.0 param1=0.35 param2=0.5 ! \
  'video/x-raw(memory:DMABuf),format=DMA_DRM' ! \
  pahoefilter effect=grade strength=0.85 \
      param2=0.12 param3=0.15 ! \
  videoconvert ! x264enc ! mp4mux ! \
  filesink location=out.mp4
```

Verified on Steam Deck (RADV VANGOGH, Mesa 26.2.8): `pahoefilter` 1 is configured
`in=SystemMemory, out=DMABuf` and `pahoefilter` 2 `in=DMABuf, out=DMABuf`; the two-filter
zero-copy chain processed 600 frames of 1920x1080 RGBA in 3.48 s (~173 fps). The clip encode
path uses the host only after the second filter stage (for FFmpeg or `x264enc`).

## License

MIT — see [LICENSE](LICENSE).
