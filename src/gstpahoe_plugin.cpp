#include "gstpahoefilter.hpp"

#include <gst/gst.h>

static gboolean plugin_init(GstPlugin *plugin) {
    return gst_element_register(plugin, "pahoefilter", GST_RANK_NONE, GST_TYPE_PAHOE_FILTER);
}

GST_PLUGIN_DEFINE(
    GST_VERSION_MAJOR,
    GST_VERSION_MINOR,
    pahoe,
    "pahoehoe Vulkan + Slang GPU video filter (SystemMemory & zero-copy DMA-BUF)",
    plugin_init,
    PACKAGE_VERSION,
    GST_PAHOE_LICENSE,
    PACKAGE,
    GST_PAHOE_ORIGIN)
