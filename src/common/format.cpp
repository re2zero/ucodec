// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "ffmpeg_util.h"
#include "ucodec/ucodec.h"

#include <drm/drm_fourcc.h>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
}

#include <unistd.h>

#include "../common/uc_log.h"

#include <cstring>
#include <string>
#include <vector>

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
        case UCODEC_FMT_P010:    return AV_PIX_FMT_P010;
        case UCODEC_FMT_YUV420P10: return AV_PIX_FMT_YUV420P10;
        default: return AV_PIX_FMT_NONE;
    }
}

int ucodec_fmt_from_avpixfmt(int av_pix_fmt) {
    switch (static_cast<AVPixelFormat>(av_pix_fmt)) {
        case AV_PIX_FMT_YUV420P: return UCODEC_FMT_YUV420P;
        case AV_PIX_FMT_NV12:    return UCODEC_FMT_NV12;
        case AV_PIX_FMT_YUV422P: return UCODEC_FMT_YUV422P;
        case AV_PIX_FMT_NV16:    return UCODEC_FMT_NV16;
        case AV_PIX_FMT_BGRA:    return UCODEC_FMT_BGRA;
        case AV_PIX_FMT_P010:    return UCODEC_FMT_P010;
        case AV_PIX_FMT_YUV420P10: return UCODEC_FMT_YUV420P10;
        /* YUVJ* are FFmpeg's full-range aliases of the planar formats:
         * identical plane layouts, only the sample range differs. The
         * native h264 decoder still emits YUVJ420P for full-range
         * streams (MP4 yuvj420p screen recordings), so dropping these
         * to NONE made such frames undeliverable (black picture). The
         * range itself travels with the caller's own container/metadata
         * knowledge; the format id is the layout contract. */
        case AV_PIX_FMT_YUVJ420P: return UCODEC_FMT_YUV420P;
        case AV_PIX_FMT_YUVJ422P: return UCODEC_FMT_YUV422P;
        default: return UCODEC_FMT_NONE;
    }
}

/* E3 va_drmio: the dmabuf export/import paths run directly on libva
 * (vaExportSurfaceHandle / vaCreateSurfaces2) instead of libavutil's
 * hwcontext mapping. The wrapper session owns the VADisplay - the
 * surface IDs and displays extracted from the AVFrame/hwframes glue
 * belong to that same display, so direct calls are legal today and
 * become the natural interface when the VAAPI engines go direct
 * (E4/E5). The S4/S3 shape records carry over verbatim: export
 * flattens the r600 two-layer (R8+GR88) and iHD one-layer (NV12)
 * forms into the public NV12 descriptor; import takes single-object
 * NV12 only, modifier passthrough with MOD_INVALID on the legacy
 * linear path. */

namespace {

/* The exported fds must outlive the consumer's callback: the hold
 * keeps them open until the decoder's callback scope ends. */
struct DmabufHold : ff::DmabufHold {
    std::vector<int> fds;
    ~DmabufHold() override {
        for (int fd : fds) ::close(fd);
    }
};

VADisplay display_of(const AVFrame* hw) {
    if (!hw->hw_frames_ctx) return nullptr;
    auto* fctx = reinterpret_cast<AVHWFramesContext*>(hw->hw_frames_ctx->data);
    if (!fctx || !fctx->device_ctx) return nullptr;
    auto* dev = reinterpret_cast<AVVAAPIDeviceContext*>(fctx->device_ctx->hwctx);
    return dev ? dev->display : nullptr;
}

VADisplay display_of_frames(const ff::BufferRefPtr& frames) {
    auto* fctx = reinterpret_cast<AVHWFramesContext*>(frames->data);
    if (!fctx || !fctx->device_ctx) return nullptr;
    auto* dev = reinterpret_cast<AVVAAPIDeviceContext*>(fctx->device_ctx->hwctx);
    return dev ? dev->display : nullptr;
}

/* Shared flatten: the VA and DRM descriptor layer layouts match, so
 * the S3 combine rules port verbatim (single-layer NV12 = Intel shape;
 * R8+GR88 = Mesa r600; R8x3 = YUV420). */
bool flatten_layers(const VADRMPRIMESurfaceDescriptor& desc, int out_width,
                    int out_height, ucodec_dmabuf_frame* out,
                    std::string* err) {
    if (desc.num_objects < 1 || desc.num_layers < 1 || desc.num_layers > 4) {
        if (err) *err = "drm descriptor out of range";
        return false;
    }
    uint32_t layer_fmts[4] = {0, 0, 0, 0};
    int total_planes = 0;
    for (uint32_t l = 0; l < desc.num_layers; ++l) {
        layer_fmts[l] = desc.layers[l].drm_format;
        const auto& layer = desc.layers[l];
        for (uint32_t p = 0; p < layer.num_planes; ++p) {
            if (total_planes >= 4) {
                if (err) *err = "more than 4 planes in drm export";
                return false;
            }
            if (layer.object_index[p] >= desc.num_objects) {
                if (err) *err = "plane references missing object";
                return false;
            }
            out->fd[total_planes] =
                desc.objects[layer.object_index[p]].fd;
            out->offset[total_planes] = layer.offset[p];
            out->stride[total_planes] =
                static_cast<uint32_t>(layer.pitch[p]);
            ++total_planes;
        }
    }
    if (total_planes < 1) {
        if (err) *err = "drm export has no planes";
        return false;
    }
    uint32_t combined = 0;
    if (desc.num_layers == 1) {
        combined = layer_fmts[0];
    } else if (desc.num_layers == 2 && layer_fmts[0] == DRM_FORMAT_R8 &&
               layer_fmts[1] == DRM_FORMAT_GR88) {
        combined = DRM_FORMAT_NV12;
    } else if (desc.num_layers == 2 && layer_fmts[0] == DRM_FORMAT_R16 &&
               layer_fmts[1] == DRM_FORMAT_GR1616) {
        /* iHD's separate-layer P010 export (E5d): 16-bit Y plus
         * 16-bit interleaved UV. Mesa exports 10-bit 420 as one
         * P010 layer (the num_layers == 1 arm above). */
        combined = DRM_FORMAT_P010;
    } else if (desc.num_layers == 3 && layer_fmts[0] == DRM_FORMAT_R8 &&
               layer_fmts[1] == DRM_FORMAT_R8 &&
               layer_fmts[2] == DRM_FORMAT_R8) {
        combined = DRM_FORMAT_YUV420;
    } else {
        char tag[5] = {0, 0, 0, 0, 0};
        for (uint32_t l = 0; l < desc.num_layers && l < 4; ++l)
            tag[l] = static_cast<char>((layer_fmts[l] >> 24) & 0xff);
        if (err)
            *err = std::string("unsupported drm layer combination: ") + tag;
        return false;
    }
    out->plane_count = total_planes;
    /* Display dimensions, not the (alignment-padded) surface dims -
     * the wrapper-era export delivered hw->width/height, and the
     * consumers (EGL import, encode sessions) compare against them. */
    out->width = out_width;
    out->height = out_height;
    out->drm_format = combined;
    out->modifier = desc.objects[0].drm_format_modifier;
    return true;
}

} // namespace

/* Surface-level export (E5): the direct decoder hands its own display
 * + surface here; the AVFrame wrapper below resolves the same pair and
 * delegates. */
bool export_dmabuf_surface(VADisplay dpy, VASurfaceID surface, int width,
                           int height, ucodec_dmabuf_frame* out,
                           ff::DmabufHoldPtr* hold, std::string* err) {
    if (!dpy || surface == VA_INVALID_SURFACE || !out || !hold) {
        if (err) *err = "null argument";
        return false;
    }
    VADRMPRIMESurfaceDescriptor desc{};
    /* Read-only composed-or-separated: the S3 flatten accepts both
     * driver shapes (r600 two-layer, iHD one-layer). */
    VAStatus st = vaExportSurfaceHandle(
        dpy, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
        &desc);
    if (st != VA_STATUS_SUCCESS) {
        if (err)
            *err = std::string("vaExportSurfaceHandle: ") +
                   vaErrorStr(st);
        return false;
    }
    ULOG_DEBUG("va_drmio: export fourcc=%c%c%c%c objects=%u layers=%u "
               "mod=%llx",
               desc.fourcc & 0xff, (desc.fourcc >> 8) & 0xff,
               (desc.fourcc >> 16) & 0xff, (desc.fourcc >> 24) & 0xff,
               desc.num_objects, desc.num_layers,
               (unsigned long long)desc.objects[0].drm_format_modifier);
    for (uint32_t o = 0; o < desc.num_objects && o < 4; ++o)
        ULOG_DEBUG("va_drmio:   object[%u] fd=%d size=%u", o,
                   desc.objects[o].fd, desc.objects[o].size);
    for (uint32_t l = 0; l < desc.num_layers && l < 4; ++l)
        ULOG_DEBUG("va_drmio:   layer[%u] fmt=%c%c%c%c planes=%u "
                   "oi=%u/%u off=%u/%u pitch=%u/%u",
                   l, desc.layers[l].drm_format & 0xff,
                   (desc.layers[l].drm_format >> 8) & 0xff,
                   (desc.layers[l].drm_format >> 16) & 0xff,
                   (desc.layers[l].drm_format >> 24) & 0xff,
                   desc.layers[l].num_planes,
                   desc.layers[l].object_index[0],
                   desc.layers[l].object_index[1],
                   desc.layers[l].offset[0], desc.layers[l].offset[1],
                   desc.layers[l].pitch[0], desc.layers[l].pitch[1]);
    auto* hold_d = new (std::nothrow) DmabufHold();
    if (!hold_d) {
        for (uint32_t i = 0; i < desc.num_objects; ++i)
            ::close(desc.objects[i].fd);
        if (err) *err = "hold alloc oom";
        return false;
    }
    for (uint32_t i = 0; i < desc.num_objects; ++i)
        hold_d->fds.push_back(desc.objects[i].fd);
    if (!flatten_layers(desc, width, height, out, err)) {
        delete hold_d;
        return false;
    }
    /* The fds die exactly when the consumer is done (hold dropped by
     * the decoder's callback scope). */
    hold->reset(hold_d);
    return true;
}

bool export_dmabuf_frame(const AVFrame* hw, ucodec_dmabuf_frame* out,
                         ff::DmabufHoldPtr* hold, std::string* err) {
    if (!hw || !out || !hold) {
        if (err) *err = "null argument";
        return false;
    }
    VADisplay dpy = display_of(hw);
    if (!dpy) {
        if (err) *err = "no VADisplay on the session frame";
        return false;
    }
    const VASurfaceID surface =
        static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(hw->data[3]));
    return export_dmabuf_surface(dpy, surface, hw->width, hw->height, out,
                                 hold, err);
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
                    "multi-object dma-buf unsupported: the direct import "
                    "takes one object (VA-API supports more; widen on "
                    "evidence)");
    if (in->stride[0] == 0 || in->stride[1] == 0 || in->width <= 0 ||
        in->height <= 0 || in->width % 2 || in->height % 2)
        return bail(UCODEC_ERR_INVALID_ARG, "bad stride/dimensions");
    auto* fctx = reinterpret_cast<AVHWFramesContext*>(frames->data);
    if (in->width != fctx->width || in->height != fctx->height)
        return bail(UCODEC_ERR_INVALID_ARG,
                    "frame size does not match the session pool");
    VADisplay dpy = display_of_frames(frames);
    if (!dpy) return bail(UCODEC_ERR_DMABUF, "no VADisplay on the session");

    /* Three attributes: pixel format, memory type (selects the
     * PRIME_2/legacy import path), and the descriptor pointer. All
     * carry VA_SURFACE_ATTRIB_SETTABLE (the driver checks flags). */
    VASurfaceAttrib attrs[3]{};
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].type = VASurfaceAttribPixelFormat;
    attrs[0].value.type = VAGenericValueTypeInteger;
    attrs[0].value.value.i = VA_FOURCC_NV12;
    attrs[1].type = VASurfaceAttribMemoryType;
    attrs[1].value.type = VAGenericValueTypeInteger;
    attrs[2].type = VASurfaceAttribExternalBufferDescriptor;
    attrs[2].value.type = VAGenericValueTypePointer;

    VASurfaceID surface = VA_INVALID_SURFACE;
    VAStatus st = VA_STATUS_SUCCESS;
    /* Prime2 first (libavutil vaapi_map_from_drm shape): the attribute
     * pointer carries a full VADRMPRIMESurfaceDescriptor - per-object
     * modifiers included; the external-buffer struct has no modifier
     * field and the driver reads the wrong layout without them. */
    if (in->modifier != DRM_FORMAT_MOD_INVALID) {
        VADRMPRIMESurfaceDescriptor prime{};
        prime.fourcc = VA_FOURCC_NV12;
        prime.width = static_cast<uint32_t>(in->width);
        prime.height = static_cast<uint32_t>(in->height);
        prime.num_objects = 1;
        prime.objects[0].fd = in->fd[0];
        prime.objects[0].size = static_cast<uint32_t>(
            in->offset[1] + in->stride[1] * (in->height / 2));
        prime.objects[0].drm_format_modifier = in->modifier;
        prime.num_layers = 1;
        prime.layers[0].drm_format = DRM_FORMAT_NV12;
        prime.layers[0].num_planes = 2;
        prime.layers[0].object_index[0] = 0;
        prime.layers[0].object_index[1] = 0;
        prime.layers[0].offset[0] = in->offset[0];
        prime.layers[0].offset[1] = in->offset[1];
        prime.layers[0].pitch[0] = in->stride[0];
        prime.layers[0].pitch[1] = in->stride[1];
        attrs[1].value.value.i = static_cast<int>(
            VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);
        attrs[2].value.value.p = &prime;
        st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, in->width,
                              in->height, &surface, 1, attrs, 3);
    }
    /* Legacy fallback (also the MOD_INVALID path): linear assumption,
     * VASurfaceAttribExternalBuffers (the S4 legacy shape). */
    if (st != VA_STATUS_SUCCESS) {
        const uintptr_t fd_up = static_cast<uintptr_t>(in->fd[0]);
        VASurfaceAttribExternalBuffers ext{};
        ext.pixel_format = VA_FOURCC_NV12;
        ext.width = static_cast<uint32_t>(in->width);
        ext.height = static_cast<uint32_t>(in->height);
        ext.num_planes = 2;
        ext.pitches[0] = in->stride[0];
        ext.pitches[1] = in->stride[1];
        ext.offsets[0] = in->offset[0];
        ext.offsets[1] = in->offset[1];
        ext.buffers = const_cast<uintptr_t*>(&fd_up);
        ext.num_buffers = 1;
        ext.data_size = static_cast<uint32_t>(
            in->offset[1] + in->stride[1] * (in->height / 2));
        attrs[1].value.value.i = static_cast<int>(
            VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME);
        attrs[2].value.value.p = &ext;
        st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, in->width,
                              in->height, &surface, 1, attrs, 3);
        if (st != VA_STATUS_SUCCESS) {
            return bail(UCODEC_ERR_DMABUF,
                        std::string("vaCreateSurfaces: ") + vaErrorStr(st));
        }
        ULOG_DEBUG("va_drmio: prime2 import refused, legacy path took it");
    }

    /* Wrap the imported surface in the session's frames context - the
     * same shape libavutil's DRM->VAAPI map produced (a VAAPI frame
     * outside the pool, valid until dropped). */
    ff::FramePtr hw(av_frame_alloc());
    if (!hw) {
        vaDestroySurfaces(dpy, &surface, 1);
        return bail(UCODEC_ERR_INTERNAL, "frame alloc oom");
    }
    hw->format = AV_PIX_FMT_VAAPI;
    hw->width = in->width;
    hw->height = in->height;
    hw->data[3] = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(surface));
    hw->hw_frames_ctx = av_buffer_ref(frames.get());
    if (!hw->hw_frames_ctx) {
        vaDestroySurfaces(dpy, &surface, 1);
        return bail(UCODEC_ERR_INTERNAL, "frames ctx ref oom");
    }
    /* Keep a canonical reference so the surface destroy is explicit
     * and ordered when the frame dies. */
    auto* surf = new VASurfaceID(surface);
    hw->buf[0] = av_buffer_create(reinterpret_cast<uint8_t*>(surf), 0,
                                  [](void*, uint8_t* data) {
                                      delete reinterpret_cast<VASurfaceID*>(
                                          data);
                                  },
                                  nullptr, 0);
    if (!hw->buf[0]) {
        vaDestroySurfaces(dpy, &surface, 1);
        delete surf;
        return bail(UCODEC_ERR_INTERNAL, "buffer create oom");
    }
    *out = std::move(hw);
    return UCODEC_OK;
}

} // namespace ucodec

extern "C" int ucodec_format_plane_count(int ucodec_fmt) {
    switch (ucodec_fmt) {
        case UCODEC_FMT_YUV420P: return 3; /* planar Y, U, V            */
        case UCODEC_FMT_NV12:
        case UCODEC_FMT_NV16:
        case UCODEC_FMT_P010:    return 2; /* semi-planar: Y + interl.  */
        case UCODEC_FMT_YUV422P:
        case UCODEC_FMT_YUV420P10: return 3; /* planar Y, U, V          */
        case UCODEC_FMT_BGRA:    return 1; /* packed                    */
        default:                 return 0;
    }
}
