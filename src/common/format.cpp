// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "ffmpeg_util.h"
#include "ucodec/ucodec.h"

#include <drm/drm_fourcc.h>

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
}

#include <cctype>
#include <cstring>

namespace ucodec {

std::string ff::err2str(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof(buf));
    return buf;
}

int avpixfmt_from_ucodec_fmt(int ucodec_fmt) {
    switch (ucodec_fmt) {
        case UCODEC_FMT_YUV420P: return AV_PIX_FMT_YUV420P;
        case UCODEC_FMT_NV12:    return AV_PIX_FMT_NV12;
        case UCODEC_FMT_YUV422P: return AV_PIX_FMT_YUV422P;
        case UCODEC_FMT_NV16:    return AV_PIX_FMT_NV16;
        case UCODEC_FMT_BGRA:    return AV_PIX_FMT_BGRA;
        default: return AV_PIX_FMT_NONE;
    }
}

int ucodec_fmt_from_avpixfmt(int avpix_fmt) {
    switch (static_cast<AVPixelFormat>(avpix_fmt)) {
        case AV_PIX_FMT_YUV420P: return UCODEC_FMT_YUV420P;
        case AV_PIX_FMT_NV12:    return UCODEC_FMT_NV12;
        case AV_PIX_FMT_YUV422P: return UCODEC_FMT_YUV422P;
        case AV_PIX_FMT_NV16:    return UCODEC_FMT_NV16;
        case AV_PIX_FMT_BGRA:    return UCODEC_FMT_BGRA;
        default: return UCODEC_FMT_NONE;
    }
}

std::string canonical_codec(const char* codec) {
    if (!codec) return "";
    std::string s(codec);
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "h264" || s == "avc") return "h264";
    if (s == "hevc" || s == "h265") return "hevc";
    return "";
}

bool export_dmabuf_frame(const AVFrame* hw, ucodec_dmabuf_frame* out,
                         ff::FramePtr* hold, std::string* err) {
    if (!hw || !out || !hold) return false;
    ff::FramePtr prime = ff::make_frame();
    if (!prime) {
        if (err) *err = "frame alloc oom";
        return false;
    }
    prime->format = AV_PIX_FMT_DRM_PRIME;
    const int ret = av_hwframe_map(prime.get(), hw, AV_HWFRAME_MAP_READ);
    if (ret < 0) {
        if (err) *err = "hwframe_map(drm_prime): " + ff::err2str(ret);
        return false;
    }
    const auto* desc =
        reinterpret_cast<const AVDRMFrameDescriptor*>(prime->data[0]);
    if (!desc || desc->nb_objects < 1 || desc->nb_layers < 1 ||
        desc->nb_layers > 4) {
        if (err) *err = "drm descriptor out of range";
        return false;
    }

    /* Flatten layers into planes. Single-layer NV12 is the Intel-style
     * export; Mesa r600 hands out one R8 layer (Y) plus one GR88 layer
     * (interleaved UV) - both normalize to DRM_FORMAT_NV12 below. */
    uint32_t layer_fmts[4] = {0, 0, 0, 0};
    int total_planes = 0;
    for (int l = 0; l < desc->nb_layers; ++l) {
        layer_fmts[l] = desc->layers[l].format;
        const AVDRMLayerDescriptor& layer = desc->layers[l];
        for (int p = 0; p < layer.nb_planes; ++p) {
            if (total_planes >= 4) {
                if (err) *err = "more than 4 planes in drm export";
                return false;
            }
            const AVDRMPlaneDescriptor& pl = layer.planes[p];
            if (pl.object_index >= desc->nb_objects) {
                if (err) *err = "plane references missing object";
                return false;
            }
            out->fd[total_planes] = desc->objects[pl.object_index].fd;
            out->offset[total_planes] = pl.offset;
            out->stride[total_planes] = static_cast<uint32_t>(pl.pitch);
            ++total_planes;
        }
    }
    if (total_planes < 1) {
        if (err) *err = "drm export has no planes";
        return false;
    }

    /* Combined image fourcc. */
    uint32_t combined = 0;
    if (desc->nb_layers == 1) {
        combined = layer_fmts[0];
    } else if (desc->nb_layers == 2 && layer_fmts[0] == DRM_FORMAT_R8 &&
               layer_fmts[1] == DRM_FORMAT_GR88) {
        combined = DRM_FORMAT_NV12;
    } else if (desc->nb_layers == 3 && layer_fmts[0] == DRM_FORMAT_R8 &&
               layer_fmts[1] == DRM_FORMAT_R8 && layer_fmts[2] == DRM_FORMAT_R8) {
        combined = DRM_FORMAT_YUV420;
    } else {
        char tag[5] = {0, 0, 0, 0, 0};
        for (int l = 0; l < desc->nb_layers && l < 4; ++l)
            tag[l] = static_cast<char>((layer_fmts[l] >> 24) & 0xff);
        if (err)
            *err = std::string("unsupported drm layer combination: ") + tag;
        return false;
    }

    out->plane_count = total_planes;
    out->width = prime->width;
    out->height = prime->height;
    out->drm_format = combined;
    out->modifier = desc->objects[0].format_modifier;
    *hold = std::move(prime); /* owns the fds: drop after the consumer is done */
    return true;
}

ucodec_status import_dmabuf_frame(const ff::BufferRefPtr& frames,
                                  const ucodec_dmabuf_frame* in,
                                  ff::FramePtr* out, std::string* err) {
    auto bail = [&](ucodec_status st, const std::string& msg) {
        if (err) *err = msg;
        return st;
    };
    if (!frames || !in || !out)
        return bail(UCODEC_ERR_INVALID_ARG, "null argument");
    /* Encoder input is the flattened S3 descriptor: only the combined
     * NV12 form is importable (VA encode sessions are NV12). Anything
     * else is refused honestly - converting means a copy, which is the
     * caller's RAM-encode decision, not ours (DESIGN section 5). */
    if (in->drm_format != DRM_FORMAT_NV12 || in->plane_count != 2)
        return bail(UCODEC_ERR_UNSUPPORTED,
                    "dmabuf input must be DRM_FORMAT_NV12 / 2 planes");
    if (in->fd[0] < 0 || in->fd[1] < 0)
        return bail(UCODEC_ERR_INVALID_ARG, "negative dma-buf fd");
    if (in->fd[0] != in->fd[1])
        return bail(UCODEC_ERR_UNSUPPORTED,
                    "multi-object dma-buf unsupported: libavutil 6.1 "
                    "imports single-object frames only");
    if (in->stride[0] == 0 || in->stride[1] == 0 || in->width <= 0 ||
        in->height <= 0 || in->width % 2 || in->height % 2)
        return bail(UCODEC_ERR_INVALID_ARG, "bad stride/dimensions");
    auto* fi = reinterpret_cast<AVHWFramesContext*>(frames->data);
    if (in->width != fi->width || in->height != fi->height)
        return bail(UCODEC_ERR_INVALID_ARG,
                    "frame size does not match the session pool");

    /* Crafted DRM_PRIME source: single object, single NV12 layer - the
     * exact form validated on r600 (2-layer R8+GR88 exports flatten into
     * this). The descriptor is heap-owned by buf[0]: ff_hwframe_map_create
     * refs the source frame, and av_frame_ref() on a non-refcounted
     * HWACCEL-format frame would fail EINVAL. With buf[0] set the whole
     * lifetime is refcounted - the VA surface is destroyed when the last
     * reference to the mapped frame drops. */
    auto* desc = static_cast<AVDRMFrameDescriptor*>(
        av_mallocz(sizeof(AVDRMFrameDescriptor)));
    if (!desc) return bail(UCODEC_ERR_INTERNAL, "descriptor alloc oom");
    desc->nb_objects = 1;
    desc->objects[0].fd = in->fd[0];
    desc->objects[0].size = in->offset[1] + in->stride[1] * (in->height / 2);
    /* DRM_FORMAT_MOD_INVALID makes libavutil take its legacy linear
     * import path - an unknown-modifier buffer is treated as linear,
     * the same assumption the EGL import makes without modifier ext. */
    desc->objects[0].format_modifier = in->modifier;
    desc->nb_layers = 1;
    desc->layers[0].format = DRM_FORMAT_NV12;
    desc->layers[0].nb_planes = 2;
    desc->layers[0].planes[0] = {0, static_cast<ptrdiff_t>(in->offset[0]),
                                  static_cast<ptrdiff_t>(in->stride[0])};
    desc->layers[0].planes[1] = {0, static_cast<ptrdiff_t>(in->offset[1]),
                                  static_cast<ptrdiff_t>(in->stride[1])};

    ff::FramePtr src(ff::make_frame());
    ff::FramePtr dst(ff::make_frame());
    if (!src || !dst) {
        av_free(desc);
        return bail(UCODEC_ERR_INTERNAL, "frame alloc oom");
    }
    src->buf[0] = av_buffer_create(reinterpret_cast<uint8_t*>(desc),
                                   sizeof(*desc),
                                   [](void*, uint8_t* data) { av_free(data); },
                                   nullptr, 0);
    if (!src->buf[0]) {
        av_free(desc);
        return bail(UCODEC_ERR_INTERNAL, "buffer create oom");
    }
    src->format = AV_PIX_FMT_DRM_PRIME;
    src->width = in->width;
    src->height = in->height;
    src->data[0] = reinterpret_cast<uint8_t*>(desc);

    dst->format = AV_PIX_FMT_VAAPI;
    dst->hw_frames_ctx = av_buffer_ref(frames.get());
    const int ret = av_hwframe_map(dst.get(), src.get(), AV_HWFRAME_MAP_READ);
    if (ret < 0) {
        /* av_hwframe_map preserves the caller's hw_frames_ctx ref on
         * failure; freeing dst releases it exactly once. */
        return bail(UCODEC_ERR_DMABUF,
                    "hwframe_map(vaapi import): " + ff::err2str(ret));
    }
    dst->width = in->width;
    dst->height = in->height;
    *out = std::move(dst);
    return UCODEC_OK;
}

} // namespace ucodec

extern "C" int ucodec_format_plane_count(int ucodec_fmt) {
    switch (ucodec_fmt) {
        case UCODEC_FMT_YUV420P:
        case UCODEC_FMT_NV12:
        case UCODEC_FMT_YUV422P:
        case UCODEC_FMT_NV16:
        case UCODEC_FMT_BGRA:
            return ucodec_fmt == UCODEC_FMT_BGRA ? 1 : 3;
        default:
            return 0;
    }
}
