#include "gstpahoefilter.hpp"

#include "builtin_shaders.hpp"

#include <gst/allocators/gstdmabuf.h>
#include <gst/video/video-info-dma.h>
#include <gst/video/video.h>

#include <pahoe/pahoe.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

GST_DEBUG_CATEGORY_STATIC(gst_pahoe_filter_debug);
#define GST_CAT_DEFAULT gst_pahoe_filter_debug

#define PAHOE_SYSTEM_CAPS                                                               \
    "video/x-raw, "                                                                     \
    "format = (string) { RGBA, BGRA, NV12 }, "                                          \
    "width = " GST_VIDEO_SIZE_RANGE ", "                                                \
    "height = " GST_VIDEO_SIZE_RANGE ", "                                               \
    "framerate = " GST_VIDEO_FPS_RANGE

static GstStaticPadTemplate g_sink_template = GST_STATIC_PAD_TEMPLATE(
    "sink",
    GST_PAD_SINK,
    GST_PAD_ALWAYS,
    GST_STATIC_CAPS(GST_VIDEO_DMA_DRM_CAPS_MAKE "; " PAHOE_SYSTEM_CAPS));

static GstStaticPadTemplate g_src_template = GST_STATIC_PAD_TEMPLATE(
    "src",
    GST_PAD_SRC,
    GST_PAD_ALWAYS,
    GST_STATIC_CAPS(GST_VIDEO_DMA_DRM_CAPS_MAKE "; " PAHOE_SYSTEM_CAPS));

enum {
    PROP_0,
    PROP_EFFECT,
    PROP_SHADER,
    PROP_SHADER_FILE,
    PROP_ENTRY,
    PROP_DEVICE_INDEX,
    PROP_STRENGTH,
    PROP_PARAM1,
    PROP_PARAM2,
    PROP_PARAM3,
    PROP_FRAMES_PROCESSED,
    PROP_DMABUF_IMPORTS,
    PROP_DMABUF_EXPORTS,
    PROP_DEVICE_NAME,
};

namespace {

GQuark exported_image_quark() {
    static GQuark q = g_quark_from_static_string("gst-pahoe-exported-image");
    return q;
}

/* Holds the pahoe::Image alive for as long as GStreamer/downstream retains the GstMemory.
 * Member declaration order ensures img is destroyed before dev releases the VkDevice. */
struct ExportedImageHolder {
    std::shared_ptr<pahoe::Device> dev;
    pahoe::Image img;
};

void destroy_exported_image_holder(gpointer ptr) {
    delete static_cast<ExportedImageHolder *>(ptr);
}

struct FormatEntry {
    GstVideoFormat gst_fmt;
    pahoe::ImageFormat pahoe_fmt;
    uint32_t drm_fourcc;
    const char *name;
    bool is_nv12;
};

constexpr std::array<FormatEntry, 3> kSupportedFormats{{
    {GST_VIDEO_FORMAT_RGBA, pahoe::ImageFormat::Rgba8Unorm, 0x34324241u /* AB24 */, "RGBA", false},
    {GST_VIDEO_FORMAT_BGRA, pahoe::ImageFormat::Bgra8Unorm, 0x34325241u /* AR24 */, "BGRA", false},
    {GST_VIDEO_FORMAT_NV12, pahoe::ImageFormat::Nv12,       0x3231564eu /* NV12 */, "NV12", true},
}};

const FormatEntry *find_by_gst_format(GstVideoFormat fmt) {
    for (const auto &e : kSupportedFormats) {
        if (e.gst_fmt == fmt) return &e;
    }
    return nullptr;
}

const FormatEntry *find_by_fourcc(uint32_t fourcc) {
    for (const auto &e : kSupportedFormats) {
        if (e.drm_fourcc == fourcc) return &e;
    }
    return nullptr;
}

bool parse_video_info_any(
    const GstCaps *caps,
    GstVideoInfo *out_vinfo,
    GstVideoInfoDmaDrm *out_drm,
    bool *out_is_dmabuf,
    const FormatEntry **out_fmt) {
    if (!caps || !gst_caps_is_fixed(caps)) return false;
    *out_is_dmabuf = gst_video_is_dma_drm_caps(caps);
    if (*out_is_dmabuf) {
        gst_video_info_dma_drm_init(out_drm);
        if (!gst_video_info_dma_drm_from_caps(out_drm, caps)) return false;
        const FormatEntry *fe = find_by_fourcc(out_drm->drm_fourcc);
        if (!fe) return false;
        gst_video_info_init(out_vinfo);
        if (!gst_video_info_set_format(
                out_vinfo,
                fe->gst_fmt,
                GST_VIDEO_INFO_WIDTH(&out_drm->vinfo),
                GST_VIDEO_INFO_HEIGHT(&out_drm->vinfo))) {
            return false;
        }
        GST_VIDEO_INFO_FPS_N(out_vinfo) = GST_VIDEO_INFO_FPS_N(&out_drm->vinfo);
        GST_VIDEO_INFO_FPS_D(out_vinfo) = GST_VIDEO_INFO_FPS_D(&out_drm->vinfo);
        *out_fmt = fe;
        return true;
    }
    gst_video_info_init(out_vinfo);
    if (!gst_video_info_from_caps(out_vinfo, caps)) return false;
    const FormatEntry *fe = find_by_gst_format(GST_VIDEO_INFO_FORMAT(out_vinfo));
    if (!fe) return false;
    *out_fmt = fe;
    return true;
}

std::string read_text_file(const std::string &path) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("Failed to open shader file: " + path);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

struct DeviceState {
    std::shared_ptr<pahoe::Device> dev;
    std::string dev_name;
    bool dmabuf_drm_supported = false;
    std::array<bool, kSupportedFormats.size()> has_pref_mod{};
    std::array<uint64_t, kSupportedFormats.size()> pref_mod{};
};

void probe_dmabuf_modifiers(DeviceState &state) {
    state.dmabuf_drm_supported = false;
    state.has_pref_mod.fill(false);
    state.pref_mod.fill(0);
    if (!state.dev || !state.dev->valid()) return;

    const PahoeExternalMemoryCaps caps = state.dev->external_memory_caps();
    if (!caps.has_vkinterop || !caps.external_memory_dma_buf || !caps.image_drm_format_modifier) {
        return;
    }

    bool any_ok = false;
    for (std::size_t i = 0; i < kSupportedFormats.size(); ++i) {
        try {
            pahoe::ImageDesc desc{};
            desc.width = 64;
            desc.height = 64;
            desc.format = kSupportedFormats[i].pahoe_fmt;
            desc.tiling = pahoe::ImageTiling::DrmModifier;
            desc.handle_type = pahoe::HandleType::DmaBuf;
            desc.usage = kSupportedFormats[i].is_nv12
                ? (pahoe::image_usage::TransferSrc | pahoe::image_usage::TransferDst |
                   pahoe::image_usage::Sampled)
                : (pahoe::image_usage::TransferSrc | pahoe::image_usage::TransferDst |
                   pahoe::image_usage::Sampled | pahoe::image_usage::Storage);
            pahoe::Image probe = state.dev->create_image(desc);
            state.pref_mod[i] = probe.drm_modifier();
            state.has_pref_mod[i] = true;
            any_ok = true;
        } catch (const std::exception &) {
            state.has_pref_mod[i] = false;
        }
    }
    state.dmabuf_drm_supported = any_ok;
}

std::string drm_format_string_for(const FormatEntry &fe, uint64_t modifier) {
    gchar *raw = gst_video_dma_drm_fourcc_to_string(fe.drm_fourcc, modifier);
    std::string out = raw ? raw : "";
    g_free(raw);
    return out;
}

void copy_size_and_fps(const GstStructure *src, GstStructure *dst) {
    if (const GValue *v = gst_structure_get_value(src, "width")) {
        gst_structure_set_value(dst, "width", v);
    }
    if (const GValue *v = gst_structure_get_value(src, "height")) {
        gst_structure_set_value(dst, "height", v);
    }
    if (const GValue *v = gst_structure_get_value(src, "framerate")) {
        gst_structure_set_value(dst, "framerate", v);
    }
}

/* Extract the candidate FormatEntry indices implied by a caps structure. */
std::vector<std::size_t> candidate_format_indices(const GstStructure *s, bool is_dmabuf) {
    std::vector<std::size_t> out;
    if (is_dmabuf) {
        const GValue *v = gst_structure_get_value(s, "drm-format");
        if (!v) {
            for (std::size_t i = 0; i < kSupportedFormats.size(); ++i) out.push_back(i);
            return out;
        }
        auto add_str = [&](const gchar *str) {
            if (!str) return;
            guint64 mod = 0;
            const guint32 fourcc = gst_video_dma_drm_fourcc_from_string(str, &mod);
            for (std::size_t i = 0; i < kSupportedFormats.size(); ++i) {
                if (kSupportedFormats[i].drm_fourcc == fourcc &&
                    std::find(out.begin(), out.end(), i) == out.end()) {
                    out.push_back(i);
                }
            }
        };
        if (G_VALUE_HOLDS_STRING(v)) {
            add_str(g_value_get_string(v));
        } else if (GST_VALUE_HOLDS_LIST(v)) {
            const guint n = gst_value_list_get_size(v);
            for (guint k = 0; k < n; ++k) {
                const GValue *item = gst_value_list_get_value(v, k);
                if (G_VALUE_HOLDS_STRING(item)) add_str(g_value_get_string(item));
            }
        }
        return out;
    }

    const GValue *v = gst_structure_get_value(s, "format");
    if (!v) {
        for (std::size_t i = 0; i < kSupportedFormats.size(); ++i) out.push_back(i);
        return out;
    }
    auto add_name = [&](const gchar *str) {
        if (!str) return;
        for (std::size_t i = 0; i < kSupportedFormats.size(); ++i) {
            if (std::string_view(str) == kSupportedFormats[i].name &&
                std::find(out.begin(), out.end(), i) == out.end()) {
                out.push_back(i);
            }
        }
    };
    if (G_VALUE_HOLDS_STRING(v)) {
        add_name(g_value_get_string(v));
    } else if (GST_VALUE_HOLDS_LIST(v)) {
        const guint n = gst_value_list_get_size(v);
        for (guint k = 0; k < n; ++k) {
            const GValue *item = gst_value_list_get_value(v, k);
            if (G_VALUE_HOLDS_STRING(item)) add_name(g_value_get_string(item));
        }
    }
    return out;
}

void append_system_struct(GstCaps *caps, const GstStructure *tmpl, const std::vector<std::size_t> &indices) {
    if (indices.empty()) return;
    GstStructure *s = gst_structure_new_empty("video/x-raw");
    copy_size_and_fps(tmpl, s);
    if (indices.size() == 1) {
        gst_structure_set(s, "format", G_TYPE_STRING, kSupportedFormats[indices[0]].name, nullptr);
    } else {
        GValue list = G_VALUE_INIT;
        g_value_init(&list, GST_TYPE_LIST);
        for (std::size_t idx : indices) {
            GValue item = G_VALUE_INIT;
            g_value_init(&item, G_TYPE_STRING);
            g_value_set_string(&item, kSupportedFormats[idx].name);
            gst_value_list_append_value(&list, &item);
            g_value_unset(&item);
        }
        gst_structure_take_value(s, "format", &list);
    }
    gst_caps_append_structure(caps, s);
}

void append_dmabuf_struct(
    GstCaps *caps,
    const GstStructure *tmpl,
    const std::vector<std::size_t> &indices,
    const DeviceState &dstate,
    bool open_modifiers) {
    if (!dstate.dmabuf_drm_supported || indices.empty()) return;
    GValue list = G_VALUE_INIT;
    g_value_init(&list, GST_TYPE_LIST);
    uint32_t added = 0;

    auto add_fmt = [&](const std::string &str) {
        if (str.empty()) return;
        GValue item = G_VALUE_INIT;
        g_value_init(&item, G_TYPE_STRING);
        g_value_set_string(&item, str.c_str());
        gst_value_list_append_value(&list, &item);
        g_value_unset(&item);
        ++added;
    };

    for (std::size_t idx : indices) {
        if (!dstate.has_pref_mod[idx]) continue;
        const auto &fe = kSupportedFormats[idx];
        add_fmt(drm_format_string_for(fe, dstate.pref_mod[idx]));
        if (open_modifiers && dstate.pref_mod[idx] != 0u) {
            add_fmt(drm_format_string_for(fe, 0u));
        }
    }
    if (added == 0) {
        g_value_unset(&list);
        return;
    }
    GstStructure *s = gst_structure_new_empty("video/x-raw");
    gst_structure_set(s, "format", G_TYPE_STRING, "DMA_DRM", nullptr);
    copy_size_and_fps(tmpl, s);
    if (added == 1) {
        const GValue *only = gst_value_list_get_value(&list, 0);
        gst_structure_set_value(s, "drm-format", only);
        g_value_unset(&list);
    } else {
        gst_structure_take_value(s, "drm-format", &list);
    }
    gst_caps_append_structure_full(caps, s, gst_caps_features_new_single_static_str(GST_CAPS_FEATURE_MEMORY_DMABUF));
}

struct PahoeFilterPriv {
    std::mutex mutex;

    /* Properties */
    std::string effect = "passthrough";
    std::string shader_inline;
    std::string shader_file;
    std::string entry = "main";
    int32_t device_index = 0;
    float strength = 1.0f;
    float param1 = 0.0f;
    float param2 = 0.0f;
    float param3 = 0.0f;

    /* Stats */
    std::atomic<uint64_t> frames_processed{0};
    std::atomic<uint64_t> dmabuf_imports{0};
    std::atomic<uint64_t> dmabuf_exports{0};

    /* Vulkan / GStreamer runtime */
    DeviceState dstate;
    GstAllocator *dmabuf_alloc = nullptr;
    pahoe::Sampler sampler;
    pahoe::Kernel kernel;
    std::string compiled_key;

    /* Active stream format */
    bool caps_configured = false;
    bool in_is_dmabuf = false;
    bool out_is_dmabuf = false;
    const FormatEntry *fmt = nullptr;
    GstVideoInfo in_vinfo{};
    GstVideoInfo out_vinfo{};
    GstVideoInfoDmaDrm in_drm{};
    GstVideoInfoDmaDrm out_drm{};
    uint32_t width = 0;
    uint32_t height = 0;

    /* Reusable scratch objects (SystemMemory staging & NV12 packed output) */
    pahoe::Image src_img;
    pahoe::Image dst_img;
    pahoe::Buffer upload_y_buf;
    pahoe::Buffer upload_uv_buf;
    pahoe::Buffer download_y_buf;
    pahoe::Buffer download_uv_buf;
    pahoe::Buffer nv12_y_out_buf;
    pahoe::Buffer nv12_uv_out_buf;
    std::vector<uint8_t> staging_host;
};

} // namespace

struct _GstPahoeFilter {
    GstBaseTransform parent;
    PahoeFilterPriv *priv;
};

G_DEFINE_TYPE_WITH_CODE(
    GstPahoeFilter,
    gst_pahoe_filter,
    GST_TYPE_BASE_TRANSFORM,
    GST_DEBUG_CATEGORY_INIT(gst_pahoe_filter_debug, "pahoefilter", 0, "pahoehoe Vulkan+Slang filter"))

static bool ensure_device_locked(GstPahoeFilter *self) {
    auto *p = self->priv;
    if (p->dstate.dev && p->dstate.dev->valid()) return true;
    try {
        p->dstate.dev = std::make_shared<pahoe::Device>(p->device_index);
        p->dstate.dev_name = std::string(p->dstate.dev->name());
        probe_dmabuf_modifiers(p->dstate);
        p->sampler = p->dstate.dev->create_sampler(pahoe::SamplerDesc{
            .mag_filter = pahoe::Filter::Linear,
            .min_filter = pahoe::Filter::Linear,
            .mipmap_mode = pahoe::Filter::Nearest,
            .address_u = pahoe::AddressMode::ClampToEdge,
            .address_v = pahoe::AddressMode::ClampToEdge,
            .address_w = pahoe::AddressMode::ClampToEdge,
        });
        GST_INFO_OBJECT(
            self,
            "Opened Vulkan device %d: %s (DMA-BUF DRM modifiers: %s)",
            p->device_index,
            p->dstate.dev_name.c_str(),
            p->dstate.dmabuf_drm_supported ? "yes" : "no");
        return true;
    } catch (const std::exception &e) {
        GST_ERROR_OBJECT(self, "Failed to initialize pahoehoe device %d: %s", p->device_index, e.what());
        p->dstate.dev.reset();
        p->dstate.dev_name.clear();
        p->dstate.dmabuf_drm_supported = false;
        return false;
    }
}

static bool ensure_kernel_locked(GstPahoeFilter *self) {
    auto *p = self->priv;
    if (!p->fmt) return false;
    const bool is_nv12 = p->fmt->is_nv12;

    std::string source_key;
    if (!p->shader_inline.empty()) {
        source_key = std::string(is_nv12 ? "nv12:inline:" : "rgba:inline:") + p->entry + ":" + p->shader_inline;
    } else if (!p->shader_file.empty()) {
        source_key = std::string(is_nv12 ? "nv12:file:" : "rgba:file:") + p->entry + ":" + p->shader_file;
    } else {
        source_key = std::string(is_nv12 ? "nv12:builtin:" : "rgba:builtin:") + p->effect;
    }

    if (p->kernel.valid() && p->compiled_key == source_key) return true;

    try {
        std::string source;
        std::string entry_name = "main";
        std::string module_name = "gst_pahoe_filter";

        if (!p->shader_inline.empty()) {
            source = p->shader_inline;
            entry_name = p->entry.empty() ? "main" : p->entry;
            module_name = "gst_pahoe_inline";
        } else if (!p->shader_file.empty()) {
            source = read_text_file(p->shader_file);
            entry_name = p->entry.empty() ? "main" : p->entry;
            module_name = p->shader_file;
        } else {
            const std::string_view builtin = gst_pahoe::lookup_builtin_shader(p->effect, is_nv12);
            if (builtin.empty()) {
                GST_ERROR_OBJECT(
                    self,
                    "Unknown effect '%s' (expected passthrough, invert, grayscale, sobel, or grade)",
                    p->effect.c_str());
                return false;
            }
            source.assign(builtin);
            module_name = std::string("builtin_") + p->effect;
        }

        if (is_nv12) {
            p->kernel = p->dstate.dev->compile_kernel_ex(
                module_name,
                source,
                entry_name,
                {
                    pahoe::ResourceDesc::sampled_image(0),
                    pahoe::ResourceDesc::sampled_image(1),
                    pahoe::ResourceDesc::sampler(2),
                    pahoe::ResourceDesc::storage_buffer(3),
                    pahoe::ResourceDesc::storage_buffer(4),
                },
                static_cast<uint32_t>(sizeof(gst_pahoe::FilterParams)));
        } else {
            p->kernel = p->dstate.dev->compile_kernel_ex(
                module_name,
                source,
                entry_name,
                {
                    pahoe::ResourceDesc::sampled_image(0),
                    pahoe::ResourceDesc::sampler(1),
                    pahoe::ResourceDesc::storage_image(2),
                },
                static_cast<uint32_t>(sizeof(gst_pahoe::FilterParams)));
        }
        p->compiled_key = std::move(source_key);
        return true;
    } catch (const std::exception &e) {
        GST_ERROR_OBJECT(self, "Shader compile failed: %s", e.what());
        p->kernel.reset();
        p->compiled_key.clear();
        return false;
    }
}

static void reset_stream_resources_locked(PahoeFilterPriv *p) {
    p->src_img.reset();
    p->dst_img.reset();
    p->upload_y_buf.reset();
    p->upload_uv_buf.reset();
    p->download_y_buf.reset();
    p->download_uv_buf.reset();
    p->nv12_y_out_buf.reset();
    p->nv12_uv_out_buf.reset();
    p->staging_host.clear();
}

static gboolean gst_pahoe_filter_start(GstBaseTransform *trans) {
    auto *self = GST_PAHOE_FILTER(trans);
    std::lock_guard<std::mutex> lock(self->priv->mutex);
    if (!self->priv->dmabuf_alloc) {
        self->priv->dmabuf_alloc = gst_dmabuf_allocator_new();
    }
    return ensure_device_locked(self) ? TRUE : FALSE;
}

static gboolean gst_pahoe_filter_stop(GstBaseTransform *trans) {
    auto *self = GST_PAHOE_FILTER(trans);
    std::lock_guard<std::mutex> lock(self->priv->mutex);
    if (self->priv->dstate.dev && self->priv->dstate.dev->valid()) {
        try {
            self->priv->dstate.dev->flush();
        } catch (const std::exception &) {
        }
    }
    reset_stream_resources_locked(self->priv);
    self->priv->kernel.reset();
    self->priv->compiled_key.clear();
    self->priv->sampler.reset();
    self->priv->dstate.dev.reset();
    self->priv->dstate.dmabuf_drm_supported = false;
    self->priv->caps_configured = false;
    if (self->priv->dmabuf_alloc) {
        gst_object_unref(self->priv->dmabuf_alloc);
        self->priv->dmabuf_alloc = nullptr;
    }
    return TRUE;
}

static GstCaps *gst_pahoe_filter_transform_caps(
    GstBaseTransform *trans,
    GstPadDirection direction,
    GstCaps *caps,
    GstCaps *filter) {
    auto *self = GST_PAHOE_FILTER(trans);
    std::lock_guard<std::mutex> lock(self->priv->mutex);
    (void)ensure_device_locked(self);

    GstCaps *ret = gst_caps_new_empty();
    const guint n = gst_caps_get_size(caps);
    for (guint i = 0; i < n; ++i) {
        const GstStructure *s = gst_caps_get_structure(caps, i);
        const GstCapsFeatures *feat = gst_caps_get_features(caps, i);
        const bool is_dmabuf =
            feat && gst_caps_features_contains(feat, GST_CAPS_FEATURE_MEMORY_DMABUF);
        const auto indices = candidate_format_indices(s, is_dmabuf);
        const bool open_mods = (direction == GST_PAD_SRC);

        if (is_dmabuf) {
            append_dmabuf_struct(ret, s, indices, self->priv->dstate, open_mods);
            append_system_struct(ret, s, indices);
        } else {
            append_system_struct(ret, s, indices);
            append_dmabuf_struct(ret, s, indices, self->priv->dstate, open_mods);
        }
    }

    if (filter) {
        GstCaps *filtered = gst_caps_intersect_full(ret, filter, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref(ret);
        ret = filtered;
    }
    return ret;
}

static GstCaps *gst_pahoe_filter_fixate_caps(
    GstBaseTransform *trans,
    GstPadDirection direction,
    GstCaps *caps,
    GstCaps *othercaps) {
    othercaps = gst_caps_truncate(othercaps);
    othercaps = gst_caps_make_writable(othercaps);

    const GstStructure *ins = gst_caps_get_structure(caps, 0);
    GstStructure *outs = gst_caps_get_structure(othercaps, 0);

    /* Match width/height/framerate from input when unfixed. */
    if (const GValue *w = gst_structure_get_value(ins, "width")) {
        if (gst_value_is_fixed(w)) gst_structure_fixate_field_nearest_int(outs, "width", g_value_get_int(w));
    }
    if (const GValue *h = gst_structure_get_value(ins, "height")) {
        if (gst_value_is_fixed(h)) gst_structure_fixate_field_nearest_int(outs, "height", g_value_get_int(h));
    }

    if (gst_video_is_dma_drm_caps(othercaps)) {
        const GValue *df = gst_structure_get_value(outs, "drm-format");
        if (df && GST_VALUE_HOLDS_LIST(df) && gst_value_list_get_size(df) > 0) {
            const GValue *first = gst_value_list_get_value(df, 0);
            gst_structure_set_value(outs, "drm-format", first);
        }
    }

    return GST_BASE_TRANSFORM_CLASS(gst_pahoe_filter_parent_class)
        ->fixate_caps(trans, direction, caps, othercaps);
}

static gboolean gst_pahoe_filter_get_unit_size(GstBaseTransform *trans, GstCaps *caps, gsize *size) {
    if (gst_video_is_dma_drm_caps(caps)) {
        /* DMA-BUF buffers are allocated directly in prepare_output_buffer. */
        *size = 1;
        return TRUE;
    }
    GstVideoInfo info;
    if (!gst_video_info_from_caps(&info, caps)) {
        GST_ERROR_OBJECT(trans, "Failed to parse video info from caps %" GST_PTR_FORMAT, caps);
        return FALSE;
    }
    *size = info.size;
    return TRUE;
}

static gboolean gst_pahoe_filter_transform_size(
    GstBaseTransform *trans,
    GstPadDirection direction,
    GstCaps *caps,
    gsize size,
    GstCaps *othercaps,
    gsize *othersize) {
    (void)direction;
    (void)caps;
    (void)size;
    return gst_pahoe_filter_get_unit_size(trans, othercaps, othersize);
}

static gboolean gst_pahoe_filter_set_caps(GstBaseTransform *trans, GstCaps *incaps, GstCaps *outcaps) {
    auto *self = GST_PAHOE_FILTER(trans);
    std::lock_guard<std::mutex> lock(self->priv->mutex);
    auto *p = self->priv;

    if (!ensure_device_locked(self)) return FALSE;

    GstVideoInfo in_vinfo{}, out_vinfo{};
    GstVideoInfoDmaDrm in_drm{}, out_drm{};
    bool in_dmabuf = false, out_dmabuf = false;
    const FormatEntry *in_fmt = nullptr, *out_fmt = nullptr;

    if (!parse_video_info_any(incaps, &in_vinfo, &in_drm, &in_dmabuf, &in_fmt)) {
        GST_ERROR_OBJECT(self, "Unsupported input caps: %" GST_PTR_FORMAT, incaps);
        return FALSE;
    }
    if (!parse_video_info_any(outcaps, &out_vinfo, &out_drm, &out_dmabuf, &out_fmt)) {
        GST_ERROR_OBJECT(self, "Unsupported output caps: %" GST_PTR_FORMAT, outcaps);
        return FALSE;
    }
    if (in_fmt->gst_fmt != out_fmt->gst_fmt) {
        GST_ERROR_OBJECT(self, "Input format %s != output format %s", in_fmt->name, out_fmt->name);
        return FALSE;
    }
    const uint32_t w = static_cast<uint32_t>(GST_VIDEO_INFO_WIDTH(&in_vinfo));
    const uint32_t h = static_cast<uint32_t>(GST_VIDEO_INFO_HEIGHT(&in_vinfo));
    if (w != static_cast<uint32_t>(GST_VIDEO_INFO_WIDTH(&out_vinfo)) ||
        h != static_cast<uint32_t>(GST_VIDEO_INFO_HEIGHT(&out_vinfo))) {
        GST_ERROR_OBJECT(self, "Mismatched input/output dimensions");
        return FALSE;
    }
    if (in_fmt->is_nv12 && ((w & 3u) != 0u || (h & 1u) != 0u)) {
        GST_ERROR_OBJECT(
            self,
            "NV12 requires width divisible by 4 and even height (got %ux%u)",
            w,
            h);
        return FALSE;
    }

    reset_stream_resources_locked(p);
    p->in_vinfo = in_vinfo;
    p->out_vinfo = out_vinfo;
    p->in_drm = in_drm;
    p->out_drm = out_drm;
    p->in_is_dmabuf = in_dmabuf;
    p->out_is_dmabuf = out_dmabuf;
    p->fmt = in_fmt;
    p->width = w;
    p->height = h;

    if (!ensure_kernel_locked(self)) return FALSE;

    try {
        const uint32_t usage = in_fmt->is_nv12
            ? (pahoe::image_usage::TransferSrc | pahoe::image_usage::TransferDst | pahoe::image_usage::Sampled)
            : (pahoe::image_usage::TransferSrc | pahoe::image_usage::TransferDst |
               pahoe::image_usage::Sampled | pahoe::image_usage::Storage);

        if (!in_dmabuf) {
            pahoe::ImageDesc desc{};
            desc.width = w;
            desc.height = h;
            desc.format = in_fmt->pahoe_fmt;
            desc.usage = usage;
            desc.tiling = pahoe::ImageTiling::Auto;
            desc.handle_type = pahoe::HandleType::Auto;
            p->src_img = p->dstate.dev->create_image(desc);

            if (in_fmt->is_nv12) {
                p->upload_y_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * h);
                p->upload_uv_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * (h / 2u));
            } else {
                p->upload_y_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * h * 4u);
            }
        }

        if (!out_dmabuf) {
            pahoe::ImageDesc desc{};
            desc.width = w;
            desc.height = h;
            desc.format = in_fmt->pahoe_fmt;
            desc.usage = usage;
            desc.tiling = pahoe::ImageTiling::Auto;
            desc.handle_type = pahoe::HandleType::Auto;
            p->dst_img = p->dstate.dev->create_image(desc);

            if (in_fmt->is_nv12) {
                p->download_y_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * h);
                p->download_uv_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * (h / 2u));
            } else {
                p->download_y_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * h * 4u);
            }
        }

        if (in_fmt->is_nv12) {
            p->nv12_y_out_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * h);
            p->nv12_uv_out_buf = p->dstate.dev->create_buffer(static_cast<uint64_t>(w) * (h / 2u));
        }

        p->caps_configured = true;
        GST_INFO_OBJECT(
            self,
            "Configured %ux%u %s (in=%s, out=%s)",
            w,
            h,
            in_fmt->name,
            in_dmabuf ? "DMABuf" : "SystemMemory",
            out_dmabuf ? "DMABuf" : "SystemMemory");
        return TRUE;
    } catch (const std::exception &e) {
        GST_ERROR_OBJECT(self, "Failed to allocate GPU resources: %s", e.what());
        reset_stream_resources_locked(p);
        p->caps_configured = false;
        return FALSE;
    }
}

static GstFlowReturn gst_pahoe_filter_prepare_output_buffer(
    GstBaseTransform *trans,
    GstBuffer *inbuf,
    GstBuffer **outbuf) {
    auto *self = GST_PAHOE_FILTER(trans);
    PahoeFilterPriv *p = self->priv;

    {
        std::lock_guard<std::mutex> lock(p->mutex);
        if (!p->out_is_dmabuf) {
            goto fallback_parent;
        }
        if (!p->caps_configured || !p->dmabuf_alloc || !p->dstate.dev || !p->dstate.dev->valid()) {
            GST_ERROR_OBJECT(self, "prepare_output_buffer called before device/caps ready");
            return GST_FLOW_ERROR;
        }

        try {
            const uint32_t usage = p->fmt->is_nv12
                ? (pahoe::image_usage::TransferSrc | pahoe::image_usage::TransferDst |
                   pahoe::image_usage::Sampled)
                : (pahoe::image_usage::TransferSrc | pahoe::image_usage::TransferDst |
                   pahoe::image_usage::Sampled | pahoe::image_usage::Storage);

            pahoe::ImageDesc desc{};
            desc.width = p->width;
            desc.height = p->height;
            desc.format = p->fmt->pahoe_fmt;
            desc.usage = usage;
            desc.tiling = pahoe::ImageTiling::DrmModifier;
            desc.drm_modifier = p->out_drm.drm_modifier;
            desc.handle_type = pahoe::HandleType::DmaBuf;

            pahoe::Image img = p->dstate.dev->create_image(desc);
            pahoe::ExternalImage ext = img.export_external(pahoe::HandleType::DmaBuf);

            GstMemory *mem = gst_dmabuf_allocator_alloc_with_flags(
                p->dmabuf_alloc,
                ext.fd.release(),
                static_cast<gsize>(ext.allocation_size),
                GST_FD_MEMORY_FLAG_NONE);
            if (!mem) {
                GST_ERROR_OBJECT(self, "gst_dmabuf_allocator_alloc_with_flags failed");
                return GST_FLOW_ERROR;
            }

            auto *holder = new ExportedImageHolder{p->dstate.dev, std::move(img)};
            gst_mini_object_set_qdata(
                GST_MINI_OBJECT_CAST(mem),
                exported_image_quark(),
                holder,
                destroy_exported_image_holder);

            GstBuffer *buf = gst_buffer_new();
            gst_buffer_append_memory(buf, mem);

            gsize offsets[GST_VIDEO_MAX_PLANES] = {};
            gint strides[GST_VIDEO_MAX_PLANES] = {};
            const guint n_planes = std::min<guint>(ext.plane_count, GST_VIDEO_MAX_PLANES);
            for (guint i = 0; i < n_planes; ++i) {
                offsets[i] = static_cast<gsize>(ext.plane_layouts[i].offset);
                strides[i] = static_cast<gint>(ext.plane_layouts[i].row_pitch);
            }
            gst_buffer_add_video_meta_full(
                buf,
                GST_VIDEO_FRAME_FLAG_NONE,
                p->fmt->gst_fmt,
                static_cast<gint>(p->width),
                static_cast<gint>(p->height),
                n_planes,
                offsets,
                strides);

            gst_buffer_copy_into(buf, inbuf, GST_BUFFER_COPY_TIMESTAMPS, 0, -1);
            *outbuf = buf;
            p->dmabuf_exports.fetch_add(1, std::memory_order_relaxed);
            return GST_FLOW_OK;
        } catch (const std::exception &e) {
            GST_ERROR_OBJECT(self, "DMA-BUF export failed: %s", e.what());
            return GST_FLOW_ERROR;
        }
    }

fallback_parent:
    return GST_BASE_TRANSFORM_CLASS(gst_pahoe_filter_parent_class)
        ->prepare_output_buffer(trans, inbuf, outbuf);
}

static void upload_plane_packed(
    pahoe::Buffer &dst_buf,
    const uint8_t *src_ptr,
    gint src_stride,
    uint32_t row_bytes,
    uint32_t rows,
    std::vector<uint8_t> &scratch) {
    if (src_stride == static_cast<gint>(row_bytes)) {
        dst_buf.upload_bytes(std::as_bytes(std::span<const uint8_t>(src_ptr, static_cast<std::size_t>(row_bytes) * rows)));
        return;
    }
    scratch.resize(static_cast<std::size_t>(row_bytes) * rows);
    for (uint32_t y = 0; y < rows; ++y) {
        std::memcpy(scratch.data() + static_cast<std::size_t>(y) * row_bytes, src_ptr + y * src_stride, row_bytes);
    }
    dst_buf.upload_bytes(std::as_bytes(std::span<const uint8_t>(scratch.data(), scratch.size())));
}

static void download_plane_packed(
    const pahoe::Buffer &src_buf,
    uint8_t *dst_ptr,
    gint dst_stride,
    uint32_t row_bytes,
    uint32_t rows,
    std::vector<uint8_t> &scratch) {
    if (dst_stride == static_cast<gint>(row_bytes)) {
        src_buf.download_bytes(std::as_writable_bytes(std::span<uint8_t>(dst_ptr, static_cast<std::size_t>(row_bytes) * rows)));
        return;
    }
    scratch.resize(static_cast<std::size_t>(row_bytes) * rows);
    src_buf.download_bytes(std::as_writable_bytes(std::span<uint8_t>(scratch.data(), scratch.size())));
    for (uint32_t y = 0; y < rows; ++y) {
        std::memcpy(dst_ptr + y * dst_stride, scratch.data() + static_cast<std::size_t>(y) * row_bytes, row_bytes);
    }
}

static GstFlowReturn gst_pahoe_filter_transform(
    GstBaseTransform *trans,
    GstBuffer *inbuf,
    GstBuffer *outbuf) {
    auto *self = GST_PAHOE_FILTER(trans);
    std::lock_guard<std::mutex> lock(self->priv->mutex);
    auto *p = self->priv;

    if (!p->caps_configured || !ensure_device_locked(self) || !ensure_kernel_locked(self)) {
        GST_ERROR_OBJECT(self, "Filter not configured");
        return GST_FLOW_ERROR;
    }

    try {
        pahoe::Image imported_in;
        const pahoe::Image *src_img = nullptr;

        if (p->in_is_dmabuf) {
            if (gst_buffer_n_memory(inbuf) < 1) {
                GST_ERROR_OBJECT(self, "DMA-BUF input buffer has no memory blocks");
                return GST_FLOW_ERROR;
            }
            GstMemory *mem = gst_buffer_peek_memory(inbuf, 0);
            if (!gst_is_dmabuf_memory(mem)) {
                GST_ERROR_OBJECT(self, "Expected DMABuf memory on input buffer");
                return GST_FLOW_ERROR;
            }
            const int fd = gst_dmabuf_memory_get_fd(mem);
            const gsize mem_size = gst_memory_get_sizes(mem, nullptr, nullptr);
            GstVideoMeta *vmeta = gst_buffer_get_video_meta(inbuf);

            PahoeExternalImageDesc desc{};
            desc.fd = fd;
            desc.handle_type = static_cast<int32_t>(pahoe::HandleType::DmaBuf);
            desc.format = static_cast<int32_t>(p->fmt->pahoe_fmt);
            desc.tiling = static_cast<int32_t>(pahoe::ImageTiling::DrmModifier);
            desc.width = p->width;
            desc.height = p->height;
            desc.usage = pahoe::image_usage::TransferSrc | pahoe::image_usage::Sampled;
            desc.drm_modifier = p->in_drm.drm_modifier;
            desc.allocation_size = static_cast<uint64_t>(mem_size);

            const uint32_t n_planes = vmeta
                ? std::min<uint32_t>(vmeta->n_planes, PAHOE_IMAGE_MAX_PLANES)
                : static_cast<uint32_t>(GST_VIDEO_INFO_N_PLANES(&p->in_vinfo));
            desc.plane_count = n_planes;
            for (uint32_t i = 0; i < n_planes; ++i) {
                const uint64_t off = vmeta
                    ? static_cast<uint64_t>(vmeta->offset[i])
                    : static_cast<uint64_t>(GST_VIDEO_INFO_PLANE_OFFSET(&p->in_vinfo, i));
                const uint64_t stride = vmeta
                    ? static_cast<uint64_t>(vmeta->stride[i])
                    : static_cast<uint64_t>(GST_VIDEO_INFO_PLANE_STRIDE(&p->in_vinfo, i));
                const uint64_t next_off = (i + 1u < n_planes)
                    ? (vmeta ? static_cast<uint64_t>(vmeta->offset[i + 1u])
                             : static_cast<uint64_t>(GST_VIDEO_INFO_PLANE_OFFSET(&p->in_vinfo, i + 1u)))
                    : static_cast<uint64_t>(mem_size);
                desc.plane_layouts[i].offset = off;
                desc.plane_layouts[i].row_pitch = stride;
                desc.plane_layouts[i].size = next_off > off ? (next_off - off) : 0u;
            }

            imported_in = p->dstate.dev->import_image(desc);
            src_img = &imported_in;
            p->dmabuf_imports.fetch_add(1, std::memory_order_relaxed);
        } else {
            GstVideoFrame frame;
            if (!gst_video_frame_map(&frame, &p->in_vinfo, inbuf, GST_MAP_READ)) {
                GST_ERROR_OBJECT(self, "Failed to map input video frame");
                return GST_FLOW_ERROR;
            }
            if (p->fmt->is_nv12) {
                upload_plane_packed(
                    p->upload_y_buf,
                    static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)),
                    GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0),
                    p->width,
                    p->height,
                    p->staging_host);
                upload_plane_packed(
                    p->upload_uv_buf,
                    static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 1)),
                    GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 1),
                    p->width,
                    p->height / 2u,
                    p->staging_host);
                gst_video_frame_unmap(&frame);
                p->src_img.copy_from(p->upload_y_buf, 0, 0);
                p->src_img.copy_from(p->upload_uv_buf, 1, 0);
            } else {
                upload_plane_packed(
                    p->upload_y_buf,
                    static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)),
                    GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0),
                    p->width * 4u,
                    p->height,
                    p->staging_host);
                gst_video_frame_unmap(&frame);
                p->src_img.copy_from(p->upload_y_buf, 0, 0);
            }
            src_img = &p->src_img;
        }

        pahoe::Image *dst_img = nullptr;
        if (p->out_is_dmabuf) {
            GstMemory *mem = gst_buffer_peek_memory(outbuf, 0);
            auto *holder = mem
                ? static_cast<ExportedImageHolder *>(
                      gst_mini_object_get_qdata(GST_MINI_OBJECT_CAST(mem), exported_image_quark()))
                : nullptr;
            if (!holder || !holder->img.valid()) {
                GST_ERROR_OBJECT(self, "Missing exported pahoe::Image on DMA-BUF output buffer");
                return GST_FLOW_ERROR;
            }
            dst_img = &holder->img;
        } else {
            dst_img = &p->dst_img;
        }

        const uint64_t frame_idx = p->frames_processed.load(std::memory_order_relaxed);
        const float time_sec = GST_BUFFER_PTS_IS_VALID(inbuf)
            ? static_cast<float>(GST_BUFFER_PTS(inbuf)) * 1e-9f
            : 0.0f;
        const gst_pahoe::FilterParams pc{
            .width = p->width,
            .height = p->height,
            .frame = static_cast<uint32_t>(frame_idx),
            .time_sec = time_sec,
            .p0 = p->strength,
            .p1 = p->param1,
            .p2 = p->param2,
            .p3 = p->param3,
        };

        if (p->fmt->is_nv12) {
            const uint32_t words_x = (p->width + 3u) / 4u;
            const pahoe::Grid grid{(words_x + 7u) / 8u, (p->height + 7u) / 8u, 1u};
            p->kernel.dispatch(
                {
                    pahoe::KernelArg::image(*src_img, 0),
                    pahoe::KernelArg::image(*src_img, 1),
                    pahoe::KernelArg::sampler(p->sampler),
                    pahoe::KernelArg::buffer(p->nv12_y_out_buf),
                    pahoe::KernelArg::buffer(p->nv12_uv_out_buf),
                },
                pc,
                grid);
            dst_img->copy_from(p->nv12_y_out_buf, 0, 0);
            dst_img->copy_from(p->nv12_uv_out_buf, 1, 0);
        } else {
            const pahoe::Grid grid{(p->width + 7u) / 8u, (p->height + 7u) / 8u, 1u};
            p->kernel.dispatch(
                {
                    pahoe::KernelArg::image(*src_img, 0),
                    pahoe::KernelArg::sampler(p->sampler),
                    pahoe::KernelArg::image(*dst_img, 0),
                },
                pc,
                grid);
        }

        /* Ensure all GPU writes are visible before handing the buffer downstream (especially DMA-BUF). */
        p->dstate.dev->flush();

        if (!p->out_is_dmabuf) {
            GstVideoFrame frame;
            if (!gst_video_frame_map(&frame, &p->out_vinfo, outbuf, GST_MAP_WRITE)) {
                GST_ERROR_OBJECT(self, "Failed to map output video frame");
                return GST_FLOW_ERROR;
            }
            if (p->fmt->is_nv12) {
                dst_img->copy_to(p->download_y_buf, 0, 0);
                dst_img->copy_to(p->download_uv_buf, 1, 0);
                download_plane_packed(
                    p->download_y_buf,
                    static_cast<uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)),
                    GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0),
                    p->width,
                    p->height,
                    p->staging_host);
                download_plane_packed(
                    p->download_uv_buf,
                    static_cast<uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 1)),
                    GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 1),
                    p->width,
                    p->height / 2u,
                    p->staging_host);
            } else {
                dst_img->copy_to(p->download_y_buf, 0, 0);
                download_plane_packed(
                    p->download_y_buf,
                    static_cast<uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)),
                    GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0),
                    p->width * 4u,
                    p->height,
                    p->staging_host);
            }
            gst_video_frame_unmap(&frame);
        }

        p->frames_processed.fetch_add(1, std::memory_order_relaxed);
        return GST_FLOW_OK;
    } catch (const std::exception &e) {
        GST_ERROR_OBJECT(self, "Transform failed: %s", e.what());
        return GST_FLOW_ERROR;
    }
}

static void gst_pahoe_filter_set_property(GObject *obj, guint prop_id, const GValue *value, GParamSpec *pspec) {
    auto *self = GST_PAHOE_FILTER(obj);
    std::lock_guard<std::mutex> lock(self->priv->mutex);
    auto *p = self->priv;
    switch (prop_id) {
        case PROP_EFFECT:
            p->effect = g_value_get_string(value) ? g_value_get_string(value) : "passthrough";
            p->compiled_key.clear();
            break;
        case PROP_SHADER:
            p->shader_inline = g_value_get_string(value) ? g_value_get_string(value) : "";
            p->compiled_key.clear();
            break;
        case PROP_SHADER_FILE:
            p->shader_file = g_value_get_string(value) ? g_value_get_string(value) : "";
            p->compiled_key.clear();
            break;
        case PROP_ENTRY:
            p->entry = g_value_get_string(value) ? g_value_get_string(value) : "main";
            p->compiled_key.clear();
            break;
        case PROP_DEVICE_INDEX:
            p->device_index = g_value_get_int(value);
            break;
        case PROP_STRENGTH:
            p->strength = g_value_get_float(value);
            break;
        case PROP_PARAM1:
            p->param1 = g_value_get_float(value);
            break;
        case PROP_PARAM2:
            p->param2 = g_value_get_float(value);
            break;
        case PROP_PARAM3:
            p->param3 = g_value_get_float(value);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, prop_id, pspec);
            break;
    }
}

static void gst_pahoe_filter_get_property(GObject *obj, guint prop_id, GValue *value, GParamSpec *pspec) {
    auto *self = GST_PAHOE_FILTER(obj);
    auto *p = self->priv;
    switch (prop_id) {
        case PROP_EFFECT: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_string(value, p->effect.c_str());
            break;
        }
        case PROP_SHADER: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_string(value, p->shader_inline.c_str());
            break;
        }
        case PROP_SHADER_FILE: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_string(value, p->shader_file.c_str());
            break;
        }
        case PROP_ENTRY: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_string(value, p->entry.c_str());
            break;
        }
        case PROP_DEVICE_INDEX: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_int(value, p->device_index);
            break;
        }
        case PROP_STRENGTH: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_float(value, p->strength);
            break;
        }
        case PROP_PARAM1: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_float(value, p->param1);
            break;
        }
        case PROP_PARAM2: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_float(value, p->param2);
            break;
        }
        case PROP_PARAM3: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_float(value, p->param3);
            break;
        }
        case PROP_FRAMES_PROCESSED:
            g_value_set_uint64(value, p->frames_processed.load(std::memory_order_relaxed));
            break;
        case PROP_DMABUF_IMPORTS:
            g_value_set_uint64(value, p->dmabuf_imports.load(std::memory_order_relaxed));
            break;
        case PROP_DMABUF_EXPORTS:
            g_value_set_uint64(value, p->dmabuf_exports.load(std::memory_order_relaxed));
            break;
        case PROP_DEVICE_NAME: {
            std::lock_guard<std::mutex> lock(p->mutex);
            g_value_set_string(value, p->dstate.dev_name.c_str());
            break;
        }
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, prop_id, pspec);
            break;
    }
}

static void gst_pahoe_filter_finalize(GObject *obj) {
    auto *self = GST_PAHOE_FILTER(obj);
    delete self->priv;
    self->priv = nullptr;
    G_OBJECT_CLASS(gst_pahoe_filter_parent_class)->finalize(obj);
}

static void gst_pahoe_filter_class_init(GstPahoeFilterClass *klass) {
    auto *gobject_class = G_OBJECT_CLASS(klass);
    auto *element_class = GST_ELEMENT_CLASS(klass);
    auto *btrans_class = GST_BASE_TRANSFORM_CLASS(klass);

    gobject_class->set_property = gst_pahoe_filter_set_property;
    gobject_class->get_property = gst_pahoe_filter_get_property;
    gobject_class->finalize = gst_pahoe_filter_finalize;

    g_object_class_install_property(
        gobject_class,
        PROP_EFFECT,
        g_param_spec_string(
            "effect",
            "Effect",
            "Built-in Slang effect: passthrough, invert, grayscale, sobel, or grade",
            "passthrough",
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_SHADER,
        g_param_spec_string(
            "shader",
            "Inline Slang Shader",
            "Inline Slang compute shader source (overrides effect)",
            "",
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_SHADER_FILE,
        g_param_spec_string(
            "shader-file",
            "Slang Shader File",
            "Path to a .slang compute shader file (overrides effect)",
            "",
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_ENTRY,
        g_param_spec_string(
            "entry",
            "Shader Entry Point",
            "Compute entry point name for custom shader/shader-file",
            "main",
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_DEVICE_INDEX,
        g_param_spec_int(
            "device-index",
            "Vulkan Device Index",
            "Index of the Vulkan physical device to use",
            0,
            64,
            0,
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_STRENGTH,
        g_param_spec_float(
            "strength",
            "Effect Strength",
            "Push constant p0 (effect blend strength)",
            -100.0f,
            100.0f,
            1.0f,
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_PARAM1,
        g_param_spec_float(
            "param1",
            "Param 1",
            "Push constant p1 (brightness or shader-defined)",
            -100.0f,
            100.0f,
            0.0f,
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_PARAM2,
        g_param_spec_float(
            "param2",
            "Param 2",
            "Push constant p2 (contrast bias or shader-defined)",
            -100.0f,
            100.0f,
            0.0f,
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_PARAM3,
        g_param_spec_float(
            "param3",
            "Param 3",
            "Push constant p3 (saturation bias or shader-defined)",
            -100.0f,
            100.0f,
            0.0f,
            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_FRAMES_PROCESSED,
        g_param_spec_uint64(
            "frames-processed",
            "Frames Processed",
            "Number of frames processed by Vulkan compute",
            0,
            G_MAXUINT64,
            0,
            static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_DMABUF_IMPORTS,
        g_param_spec_uint64(
            "dmabuf-imports",
            "DMA-BUF Imports",
            "Number of input frames imported zero-copy via DMA-BUF",
            0,
            G_MAXUINT64,
            0,
            static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_DMABUF_EXPORTS,
        g_param_spec_uint64(
            "dmabuf-exports",
            "DMA-BUF Exports",
            "Number of output frames exported zero-copy via DMA-BUF",
            0,
            G_MAXUINT64,
            0,
            static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class,
        PROP_DEVICE_NAME,
        g_param_spec_string(
            "device-name",
            "Vulkan Device Name",
            "Active Vulkan device name",
            "",
            static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)));

    gst_element_class_set_static_metadata(
        element_class,
        "pahoehoe Vulkan + Slang Video Filter",
        "Filter/Effect/Video",
        "Run built-in or custom Slang compute shaders on RGBA/BGRA/NV12 frames via pahoehoe "
        "(SystemMemory and zero-copy Linux DMA-BUF with DRM format modifiers)",
        "Billy Blackburn");

    gst_element_class_add_static_pad_template(element_class, &g_sink_template);
    gst_element_class_add_static_pad_template(element_class, &g_src_template);

    btrans_class->start = gst_pahoe_filter_start;
    btrans_class->stop = gst_pahoe_filter_stop;
    btrans_class->transform_caps = gst_pahoe_filter_transform_caps;
    btrans_class->fixate_caps = gst_pahoe_filter_fixate_caps;
    btrans_class->get_unit_size = gst_pahoe_filter_get_unit_size;
    btrans_class->transform_size = gst_pahoe_filter_transform_size;
    btrans_class->set_caps = gst_pahoe_filter_set_caps;
    btrans_class->prepare_output_buffer = gst_pahoe_filter_prepare_output_buffer;
    btrans_class->transform = gst_pahoe_filter_transform;
    btrans_class->passthrough_on_same_caps = FALSE;
}

static void gst_pahoe_filter_init(GstPahoeFilter *self) {
    self->priv = new PahoeFilterPriv();
    gst_base_transform_set_in_place(GST_BASE_TRANSFORM(self), FALSE);
    gst_base_transform_set_qos_enabled(GST_BASE_TRANSFORM(self), FALSE);
}
