#!/usr/bin/env bash
# Filter a 1920x1080@60 clip through a custom Slang shader and a chained
# zero-copy DMA-BUF grade pass, then encode with FFmpeg's Vulkan H.264 encoder.
#
# Usage: examples/filter_clip.sh input.mp4 output.mp4
# Requires: gst-launch-1.0 with this plugin's build dir, GStreamer plugins
# (decodebin/videoconvert/fdsink), and ffmpeg with h264_vulkan.
set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "usage: $0 input.mp4 output.mp4" >&2
    exit 2
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IN="$(realpath "$1")"
OUT="$2"
GST_BIN="${GST_LAUNCH:-gst-launch-1.0}"
FFMPEG="${FFMPEG:-ffmpeg}"
BITRATE="${BITRATE:-18M}"
export GST_PLUGIN_PATH="$ROOT/build${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"

"$GST_BIN" -q \
    filesrc location="$IN" ! decodebin ! videoconvert ! \
    video/x-raw,format=RGBA,width=1920,height=1080,framerate=60/1 ! \
    pahoefilter shader-file="$ROOT/shaders/neon_edges.slang" \
        strength=1.0 param1=0.35 param2=0.5 ! \
    'video/x-raw(memory:DMABuf),format=DMA_DRM' ! \
    pahoefilter effect=grade strength=0.85 param1=0.0 param2=0.12 param3=0.15 ! \
    videoconvert ! video/x-raw,format=RGBA ! fdsink fd=1 |
"$FFMPEG" -y -hide_banner -loglevel error \
    -f rawvideo -pix_fmt rgba -s 1920x1080 -r 60 -i - -an \
    -init_hw_device vulkan=vk -filter_hw_device vk \
    -vf format=nv12,hwupload \
    -c:v h264_vulkan -b:v "$BITRATE" -maxrate 24M -bufsize 32M \
    "$OUT"
