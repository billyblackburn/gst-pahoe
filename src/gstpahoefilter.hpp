#pragma once

#include <gst/base/gstbasetransform.h>
#include <gst/gst.h>

G_BEGIN_DECLS

#define GST_TYPE_PAHOE_FILTER (gst_pahoe_filter_get_type())
G_DECLARE_FINAL_TYPE(GstPahoeFilter, gst_pahoe_filter, GST, PAHOE_FILTER, GstBaseTransform)

G_END_DECLS
