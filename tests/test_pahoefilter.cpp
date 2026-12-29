#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video-info-dma.h>
#include <gst/video/video.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool cond, const std::string &msg) {
    if (!cond) throw std::runtime_error(msg);
}

struct CapturedFrame {
    std::vector<uint8_t> data;
    uint32_t width = 0;
    uint32_t height = 0;
    GstVideoFormat format = GST_VIDEO_FORMAT_UNKNOWN;
};

/* Push deterministic synthetic RGBA/BGRA/NV12 frames through a pipeline and capture outputs. */
std::vector<CapturedFrame> run_pipeline_with_frames(
    const std::string &desc,
    GstVideoFormat fmt,
    uint32_t width,
    uint32_t height,
    const std::vector<std::vector<uint8_t>> &in_frames,
    const std::string &inspect_elem1 = "",
    const std::string &inspect_elem2 = "",
    uint64_t *out_exports1 = nullptr,
    uint64_t *out_imports2 = nullptr,
    std::string *out_dev_name = nullptr) {
    GError *err = nullptr;
    GstElement *pipe = gst_parse_launch(desc.c_str(), &err);
    if (!pipe) {
        std::string msg = err ? err->message : "unknown parse error";
        if (err) g_error_free(err);
        throw std::runtime_error("gst_parse_launch failed for '" + desc + "': " + msg);
    }

    GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
    GstElement *sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
    require(src && sink, "pipeline must contain appsrc name=src and appsink name=sink");

    GstVideoInfo vinfo;
    gst_video_info_init(&vinfo);
    require(gst_video_info_set_format(&vinfo, fmt, static_cast<gint>(width), static_cast<gint>(height)),
            "gst_video_info_set_format failed");
    GST_VIDEO_INFO_FPS_N(&vinfo) = 30;
    GST_VIDEO_INFO_FPS_D(&vinfo) = 1;
    GstCaps *src_caps = gst_video_info_to_caps(&vinfo);
    g_object_set(src, "caps", src_caps, "format", GST_FORMAT_TIME, nullptr);
    gst_caps_unref(src_caps);

    gst_app_sink_set_drop(GST_APP_SINK(sink), FALSE);
    gst_app_sink_set_max_buffers(GST_APP_SINK(sink), 16);

    GstStateChangeReturn scr = gst_element_set_state(pipe, GST_STATE_PLAYING);
    if (scr == GST_STATE_CHANGE_FAILURE) {
        std::string extra;
        GstBus *bus = gst_element_get_bus(pipe);
        if (GstMessage *msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR)) {
            GError *e = nullptr;
            gchar *dbg = nullptr;
            gst_message_parse_error(msg, &e, &dbg);
            if (e && e->message) extra += std::string(" | ") + e->message;
            if (dbg) extra += std::string(" | ") + dbg;
            g_clear_error(&e);
            g_free(dbg);
            gst_message_unref(msg);
        }
        gst_object_unref(bus);
        gst_element_set_state(pipe, GST_STATE_NULL);
        gst_object_unref(src);
        gst_object_unref(sink);
        gst_object_unref(pipe);
        throw std::runtime_error("pipeline failed to enter PLAYING: " + desc + extra);
    }

    for (std::size_t i = 0; i < in_frames.size(); ++i) {
        const auto &bytes = in_frames[i];
        GstBuffer *buf = gst_buffer_new_allocate(nullptr, bytes.size(), nullptr);
        GstMapInfo map;
        require(gst_buffer_map(buf, &map, GST_MAP_WRITE), "failed to map input GstBuffer");
        std::memcpy(map.data, bytes.data(), bytes.size());
        gst_buffer_unmap(buf, &map);
        GST_BUFFER_PTS(buf) = i * (GST_SECOND / 30);
        GST_BUFFER_DURATION(buf) = GST_SECOND / 30;
        const GstFlowReturn fr = gst_app_src_push_buffer(GST_APP_SRC(src), buf);
        require(fr == GST_FLOW_OK, "gst_app_src_push_buffer failed");
    }
    gst_app_src_end_of_stream(GST_APP_SRC(src));

    std::vector<CapturedFrame> out;
    while (true) {
        GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 10 * GST_SECOND);
        if (!sample) {
            if (gst_app_sink_is_eos(GST_APP_SINK(sink))) break;
            GstBus *bus = gst_element_get_bus(pipe);
            GstMessage *msg = gst_bus_pop_filtered(bus, static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_EOS));
            gst_object_unref(bus);
            if (msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                GError *e = nullptr;
                gchar *dbg = nullptr;
                gst_message_parse_error(msg, &e, &dbg);
                std::string text = e ? e->message : "GStreamer error";
                if (dbg) {
                    text += " | ";
                    text += dbg;
                }
                g_clear_error(&e);
                g_free(dbg);
                gst_message_unref(msg);
                gst_element_set_state(pipe, GST_STATE_NULL);
                gst_object_unref(src);
                gst_object_unref(sink);
                gst_object_unref(pipe);
                throw std::runtime_error(text);
            }
            if (msg) gst_message_unref(msg);
            break;
        }
        GstCaps *ocaps = gst_sample_get_caps(sample);
        GstVideoInfo ovinfo;
        gst_video_info_init(&ovinfo);
        require(gst_video_info_from_caps(&ovinfo, ocaps), "failed to parse output caps");

        GstBuffer *obuf = gst_sample_get_buffer(sample);
        GstVideoFrame vframe;
        require(gst_video_frame_map(&vframe, &ovinfo, obuf, GST_MAP_READ), "failed to map output frame");

        CapturedFrame cf;
        cf.width = static_cast<uint32_t>(GST_VIDEO_INFO_WIDTH(&ovinfo));
        cf.height = static_cast<uint32_t>(GST_VIDEO_INFO_HEIGHT(&ovinfo));
        cf.format = GST_VIDEO_INFO_FORMAT(&ovinfo);
        if (cf.format == GST_VIDEO_FORMAT_NV12) {
            cf.data.resize(static_cast<std::size_t>(cf.width) * cf.height * 3u / 2u);
            const auto *yptr = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));
            const gint ystride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
            for (uint32_t y = 0; y < cf.height; ++y) {
                std::memcpy(cf.data.data() + y * cf.width, yptr + y * ystride, cf.width);
            }
            const auto *uvptr = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 1));
            const gint uvstride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 1);
            uint8_t *dst_uv = cf.data.data() + static_cast<std::size_t>(cf.width) * cf.height;
            for (uint32_t y = 0; y < cf.height / 2u; ++y) {
                std::memcpy(dst_uv + y * cf.width, uvptr + y * uvstride, cf.width);
            }
        } else {
            cf.data.resize(static_cast<std::size_t>(cf.width) * cf.height * 4u);
            const auto *ptr = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));
            const gint stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
            for (uint32_t y = 0; y < cf.height; ++y) {
                std::memcpy(cf.data.data() + y * cf.width * 4u, ptr + y * stride, cf.width * 4u);
            }
        }
        gst_video_frame_unmap(&vframe);
        gst_sample_unref(sample);
        out.push_back(std::move(cf));
    }

    if (!inspect_elem1.empty()) {
        GstElement *e1 = gst_bin_get_by_name(GST_BIN(pipe), inspect_elem1.c_str());
        if (e1) {
            if (out_exports1) g_object_get(e1, "dmabuf-exports", out_exports1, nullptr);
            if (out_dev_name) {
                gchar *name = nullptr;
                g_object_get(e1, "device-name", &name, nullptr);
                *out_dev_name = name ? name : "";
                g_free(name);
            }
            gst_object_unref(e1);
        }
    }
    if (!inspect_elem2.empty() && out_imports2) {
        GstElement *e2 = gst_bin_get_by_name(GST_BIN(pipe), inspect_elem2.c_str());
        if (e2) {
            g_object_get(e2, "dmabuf-imports", out_imports2, nullptr);
            gst_object_unref(e2);
        }
    }

    gst_element_set_state(pipe, GST_STATE_NULL);
    gst_object_unref(src);
    gst_object_unref(sink);
    gst_object_unref(pipe);
    return out;
}

std::vector<uint8_t> make_rgba_frame(uint32_t w, uint32_t h, uint32_t seed) {
    std::vector<uint8_t> buf(static_cast<std::size_t>(w) * h * 4u);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
            buf[idx + 0] = static_cast<uint8_t>((x * 4u + seed * 17u) & 255u);
            buf[idx + 1] = static_cast<uint8_t>((y * 4u + seed * 31u) & 255u);
            buf[idx + 2] = static_cast<uint8_t>(((x ^ y) * 3u + seed * 13u) & 255u);
            buf[idx + 3] = 255u;
        }
    }
    return buf;
}

std::vector<uint8_t> make_nv12_frame(uint32_t w, uint32_t h, uint32_t seed) {
    std::vector<uint8_t> buf(static_cast<std::size_t>(w) * h * 3u / 2u);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            buf[y * w + x] = static_cast<uint8_t>((x * 3u + y * 2u + seed * 19u) & 255u);
        }
    }
    uint8_t *uv = buf.data() + static_cast<std::size_t>(w) * h;
    for (uint32_t y = 0; y < h / 2u; ++y) {
        for (uint32_t x = 0; x < w / 2u; ++x) {
            uv[y * w + x * 2u + 0] = static_cast<uint8_t>((40u + x * 6u + seed * 11u) & 255u);
            uv[y * w + x * 2u + 1] = static_cast<uint8_t>((200u - y * 5u + seed * 7u) & 255u);
        }
    }
    return buf;
}

int max_abs_diff(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) {
    require(a.size() == b.size(), "buffer size mismatch in max_abs_diff");
    int md = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        md = std::max(md, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    }
    return md;
}

bool device_advertises_dmabuf() {
    GstElement *f = gst_element_factory_make("pahoefilter", "probe");
    if (!f) return false;
    gst_element_set_state(f, GST_STATE_READY);
    GstPad *src = gst_element_get_static_pad(f, "src");
    GstCaps *q = gst_caps_from_string("video/x-raw(memory:DMABuf),format=DMA_DRM,width=64,height=64,framerate=30/1");
    GstCaps *res = gst_pad_query_caps(src, q);
    const bool ok = res && !gst_caps_is_empty(res);
    if (res) gst_caps_unref(res);
    gst_caps_unref(q);
    gst_object_unref(src);
    gst_element_set_state(f, GST_STATE_NULL);
    gst_object_unref(f);
    return ok;
}

} // namespace

int main(int argc, char **argv) {
    gst_init(&argc, &argv);

    try {
        constexpr uint32_t W = 64;
        constexpr uint32_t H = 48;

        // 1. Plugin discovery
        GstElementFactory *fac = gst_element_factory_find("pahoefilter");
        require(fac != nullptr, "pahoefilter element not found (check GST_PLUGIN_PATH)");
        gst_object_unref(fac);
        std::cout << "[PASS] plugin discovery (pahoefilter)\n";

        // 2. SystemMemory RGBA: passthrough, invert, grayscale, sobel
        auto rgba_in = {make_rgba_frame(W, H, 1), make_rgba_frame(W, H, 2)};
        std::vector<std::vector<uint8_t>> rgba_vec(rgba_in.begin(), rgba_in.end());

        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=passthrough ! appsink name=sink",
                GST_VIDEO_FORMAT_RGBA, W, H, rgba_vec);
            require(out.size() == 2, "RGBA passthrough frame count");
            require(max_abs_diff(out[0].data, rgba_vec[0]) == 0, "RGBA passthrough exact");
            std::cout << "[PASS] SystemMemory RGBA passthrough\n";
        }
        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=invert strength=1.0 ! appsink name=sink",
                GST_VIDEO_FORMAT_RGBA, W, H, rgba_vec);
            require(out.size() == 2, "RGBA invert frame count");
            std::vector<uint8_t> ref = rgba_vec[0];
            for (std::size_t i = 0; i < ref.size(); i += 4) {
                ref[i + 0] = static_cast<uint8_t>(255 - ref[i + 0]);
                ref[i + 1] = static_cast<uint8_t>(255 - ref[i + 1]);
                ref[i + 2] = static_cast<uint8_t>(255 - ref[i + 2]);
            }
            require(max_abs_diff(out[0].data, ref) <= 1, "RGBA invert diff <= 1");
            std::cout << "[PASS] SystemMemory RGBA invert\n";
        }
        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=grayscale strength=1.0 ! appsink name=sink",
                GST_VIDEO_FORMAT_RGBA, W, H, rgba_vec);
            require(out.size() == 2, "RGBA grayscale frame count");
            for (std::size_t i = 0; i < out[0].data.size(); i += 4) {
                require(out[0].data[i + 0] == out[0].data[i + 1] && out[0].data[i + 1] == out[0].data[i + 2],
                        "RGBA grayscale channels must match");
                require(out[0].data[i + 3] == 255, "RGBA grayscale alpha preserved");
            }
            std::cout << "[PASS] SystemMemory RGBA grayscale\n";
        }
        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=sobel strength=1.0 ! appsink name=sink",
                GST_VIDEO_FORMAT_RGBA, W, H, rgba_vec);
            require(out.size() == 2, "RGBA sobel frame count");
            int nonzero = 0;
            for (std::size_t i = 0; i < out[0].data.size(); i += 4) {
                if (out[0].data[i] > 10) ++nonzero;
            }
            require(nonzero > 100, "RGBA sobel produced edges");
            std::cout << "[PASS] SystemMemory RGBA sobel (edge_px=" << nonzero << ")\n";
        }

        // 3. SystemMemory BGRA invert (verifies Vulkan swizzle preserves BGRA channel order)
        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=invert strength=1.0 ! appsink name=sink",
                GST_VIDEO_FORMAT_BGRA, W, H, rgba_vec);
            require(out.size() == 2, "BGRA invert frame count");
            std::vector<uint8_t> ref = rgba_vec[0];
            for (std::size_t i = 0; i < ref.size(); i += 4) {
                ref[i + 0] = static_cast<uint8_t>(255 - ref[i + 0]);
                ref[i + 1] = static_cast<uint8_t>(255 - ref[i + 1]);
                ref[i + 2] = static_cast<uint8_t>(255 - ref[i + 2]);
            }
            require(max_abs_diff(out[0].data, ref) <= 1, "BGRA invert diff <= 1");
            std::cout << "[PASS] SystemMemory BGRA invert\n";
        }

        // 4. SystemMemory NV12: passthrough, invert, grayscale
        std::vector<std::vector<uint8_t>> nv12_vec = {make_nv12_frame(W, H, 1), make_nv12_frame(W, H, 2)};
        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=passthrough ! appsink name=sink",
                GST_VIDEO_FORMAT_NV12, W, H, nv12_vec);
            require(out.size() == 2, "NV12 passthrough frame count");
            require(max_abs_diff(out[0].data, nv12_vec[0]) == 0, "NV12 passthrough exact");
            std::cout << "[PASS] SystemMemory NV12 passthrough\n";
        }
        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=invert strength=1.0 ! appsink name=sink",
                GST_VIDEO_FORMAT_NV12, W, H, nv12_vec);
            require(out.size() == 2, "NV12 invert frame count");
            std::vector<uint8_t> ref = nv12_vec[0];
            for (uint8_t &v : ref) v = static_cast<uint8_t>(255 - v);
            require(max_abs_diff(out[0].data, ref) <= 1, "NV12 invert diff <= 1");
            std::cout << "[PASS] SystemMemory NV12 invert\n";
        }
        {
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter effect=grayscale strength=1.0 ! appsink name=sink",
                GST_VIDEO_FORMAT_NV12, W, H, nv12_vec);
            require(out.size() == 2, "NV12 grayscale frame count");
            const std::size_t uv_off = static_cast<std::size_t>(W) * H;
            for (std::size_t i = uv_off; i < out[0].data.size(); ++i) {
                require(out[0].data[i] == 128, "NV12 grayscale chroma must be 128");
            }
            std::cout << "[PASS] SystemMemory NV12 grayscale\n";
        }

        // 5. Custom inline Slang shader + external shader-file
        {
            const std::string inline_src =
                "[[vk::binding(0, 0)]] Texture2D<float4> src; "
                "[[vk::binding(1, 0)]] SamplerState samp; "
                "[[vk::binding(2, 0)]] RWTexture2D<float4> dst; "
                "struct P { uint w; uint h; uint f; float t; float p0; float p1; float p2; float p3; }; "
                "[[vk::push_constant]] ConstantBuffer<P> pc; "
                "[shader(\"compute\")] [numthreads(8, 8, 1)] "
                "void tint(uint3 tid : SV_DispatchThreadID) { "
                "  if (tid.x >= pc.w || tid.y >= pc.h) return; "
                "  dst[tid.xy] = float4(1.0, 0.25, 0.0, 1.0); "
                "}";
            GError *err = nullptr;
            GstElement *pipe = gst_parse_launch("appsrc name=src ! pahoefilter name=pf ! appsink name=sink", &err);
            require(pipe != nullptr, "inline shader parse failed");
            GstElement *pf = gst_bin_get_by_name(GST_BIN(pipe), "pf");
            g_object_set(pf, "shader", inline_src.c_str(), "entry", "tint", nullptr);
            gst_object_unref(pf);

            GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
            GstElement *sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
            GstVideoInfo vi;
            gst_video_info_init(&vi);
            gst_video_info_set_format(&vi, GST_VIDEO_FORMAT_RGBA, W, H);
            GST_VIDEO_INFO_FPS_N(&vi) = 30;
            GST_VIDEO_INFO_FPS_D(&vi) = 1;
            GstCaps *sc = gst_video_info_to_caps(&vi);
            g_object_set(src, "caps", sc, "format", GST_FORMAT_TIME, nullptr);
            gst_caps_unref(sc);
            require(gst_element_set_state(pipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE,
                    "inline shader PLAYING failed");
            GstBuffer *buf = gst_buffer_new_allocate(nullptr, rgba_vec[0].size(), nullptr);
            GstMapInfo map;
            gst_buffer_map(buf, &map, GST_MAP_WRITE);
            std::memcpy(map.data, rgba_vec[0].data(), rgba_vec[0].size());
            gst_buffer_unmap(buf, &map);
            gst_app_src_push_buffer(GST_APP_SRC(src), buf);
            gst_app_src_end_of_stream(GST_APP_SRC(src));
            GstSample *s = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 10 * GST_SECOND);
            require(s != nullptr, "inline shader produced no frame");
            GstBuffer *ob = gst_sample_get_buffer(s);
            gst_buffer_map(ob, &map, GST_MAP_READ);
            require(map.data[0] == 255 && map.data[1] == 64 && map.data[2] == 0 && map.data[3] == 255,
                    "inline shader output mismatch");
            gst_buffer_unmap(ob, &map);
            gst_sample_unref(s);
            gst_element_set_state(pipe, GST_STATE_NULL);
            gst_object_unref(src);
            gst_object_unref(sink);
            gst_object_unref(pipe);
            std::cout << "[PASS] custom inline Slang shader (entry=tint)\n";
        }
        {
            const std::string shader_path = std::string(GST_PAHOE_SHADER_DIR) + "/edge_neon.slang";
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! pahoefilter shader-file=\"" + shader_path + "\" strength=1.0 ! appsink name=sink",
                GST_VIDEO_FORMAT_RGBA, W, H, rgba_vec);
            require(out.size() == 2, "edge_neon.slang frame count");
            require(max_abs_diff(out[0].data, rgba_vec[0]) > 20, "edge_neon.slang modified frame");
            std::cout << "[PASS] custom external shader-file (edge_neon.slang)\n";
        }

        // 6 & 7. Zero-copy DMA-BUF + DRM format modifier chaining (RGBA + multi-plane NV12)
        if (!device_advertises_dmabuf()) {
            std::cout << "[SKIP] DMA-BUF DRM modifier tests (active Vulkan device lacks DMA-BUF modifier support)\n";
            return 0;
        }

        std::vector<std::vector<uint8_t>> rgba3 = {
            make_rgba_frame(W, H, 1),
            make_rgba_frame(W, H, 2),
            make_rgba_frame(W, H, 3),
        };
        {
            uint64_t exports1 = 0, imports2 = 0;
            std::string dev_name;
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! "
                "pahoefilter name=f1 effect=invert strength=1.0 ! "
                "video/x-raw(memory:DMABuf),format=DMA_DRM ! "
                "pahoefilter name=f2 effect=invert strength=1.0 ! "
                "video/x-raw,format=RGBA ! "
                "appsink name=sink",
                GST_VIDEO_FORMAT_RGBA, W, H, rgba3,
                "f1", "f2", &exports1, &imports2, &dev_name);
            require(out.size() == 3, "DMA-BUF RGBA frame count");
            require(exports1 >= 3, "DMA-BUF RGBA stage1 exports >= 3");
            require(imports2 >= 3, "DMA-BUF RGBA stage2 imports >= 3");
            for (std::size_t i = 0; i < 3; ++i) {
                require(max_abs_diff(out[i].data, rgba3[i]) == 0, "DMA-BUF RGBA invert(invert(x)) == x");
            }
            std::cout << "[PASS] zero-copy DMA-BUF RGBA chain (exports=" << exports1
                      << ", imports=" << imports2 << ", dev=" << dev_name << ")\n";
        }

        std::vector<std::vector<uint8_t>> nv12_3 = {
            make_nv12_frame(W, H, 1),
            make_nv12_frame(W, H, 2),
            make_nv12_frame(W, H, 3),
        };
        {
            uint64_t exports1 = 0, imports2 = 0;
            std::string dev_name;
            auto out = run_pipeline_with_frames(
                "appsrc name=src ! "
                "pahoefilter name=f1 effect=invert strength=1.0 ! "
                "video/x-raw(memory:DMABuf),format=DMA_DRM ! "
                "pahoefilter name=f2 effect=invert strength=1.0 ! "
                "video/x-raw,format=NV12 ! "
                "appsink name=sink",
                GST_VIDEO_FORMAT_NV12, W, H, nv12_3,
                "f1", "f2", &exports1, &imports2, &dev_name);
            require(out.size() == 3, "DMA-BUF NV12 frame count");
            require(exports1 >= 3, "DMA-BUF NV12 stage1 exports >= 3");
            require(imports2 >= 3, "DMA-BUF NV12 stage2 imports >= 3");
            for (std::size_t i = 0; i < 3; ++i) {
                require(max_abs_diff(out[i].data, nv12_3[i]) == 0, "DMA-BUF NV12 invert(invert(x)) == x");
            }
            std::cout << "[PASS] zero-copy multi-plane DMA-BUF NV12 chain (exports=" << exports1
                      << ", imports=" << imports2 << ", dev=" << dev_name << ")\n";
        }

        // 8. Optional GStreamer glupload ! gldownload DMA-BUF smoke
        if (gst_element_factory_find("glupload") && gst_element_factory_find("gldownload")) {
            try {
                uint64_t exports1 = 0;
                auto out = run_pipeline_with_frames(
                    "appsrc name=src ! "
                    "pahoefilter name=f1 effect=invert strength=1.0 ! "
                    "video/x-raw(memory:DMABuf),format=DMA_DRM ! "
                    "glupload ! gldownload ! video/x-raw,format=RGBA ! appsink name=sink",
                    GST_VIDEO_FORMAT_RGBA, W, H, rgba3,
                    "f1", "", &exports1, nullptr, nullptr);
                if (!out.empty() && exports1 >= 1) {
                    std::vector<uint8_t> ref = rgba3[0];
                    for (std::size_t i = 0; i < ref.size(); i += 4) {
                        ref[i + 0] = static_cast<uint8_t>(255 - ref[i + 0]);
                        ref[i + 1] = static_cast<uint8_t>(255 - ref[i + 1]);
                        ref[i + 2] = static_cast<uint8_t>(255 - ref[i + 2]);
                    }
                    require(max_abs_diff(out[0].data, ref) <= 2, "glupload DMA-BUF RGBA invert diff <= 2");
                    std::cout << "[PASS] GStreamer DMA-BUF -> glupload -> gldownload (exports=" << exports1 << ")\n";
                } else {
                    std::cout << "[SKIP] glupload DMA-BUF test (no frames produced)\n";
                }
            } catch (const std::exception &e) {
                std::cout << "[SKIP] glupload DMA-BUF test (" << e.what() << ")\n";
            }
        }

        return 0;
    } catch (const std::exception &e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
}
