// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public format helpers + VA surface dma-buf export. No libavutil
 * involvement: the export runs straight on libva and flattens the
 * driver's layer shapes into the public descriptor. */
#include "dmabuf_export.h"

#include "ucodec/ucodec.h"

#include <drm/drm_fourcc.h>

extern "C" {
#include <va/va_drmcommon.h>
}

#include <unistd.h>

#include "uc_log.h"

#include <cstring>
#include <string>
#include <vector>

namespace ucodec {

namespace {

struct DmabufHoldImpl final : DmabufHold {
    std::vector<int> fds;
    ~DmabufHoldImpl() override {
        for (int fd : fds) ::close(fd);
    }
};

/* Shared flatten: single-layer NV12 = Intel shape; R8+GR88 = Mesa
 * r600; R16+GR1616 = iHD P010; R8x3 = planar YUV420. */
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
        /* iHD's separate-layer P010 export: 16-bit Y plus 16-bit
         * interleaved UV. Mesa exports 10-bit 420 as one P010 layer. */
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
     * consumers compare against the visible size. */
    out->width = out_width;
    out->height = out_height;
    out->drm_format = combined;
    out->modifier = desc.objects[0].drm_format_modifier;
    return true;
}

} // namespace

bool export_dmabuf_surface(VADisplay dpy, VASurfaceID surface, int width,
                           int height, ucodec_dmabuf_frame* out,
                           DmabufHoldPtr* hold, std::string* err) {
    if (!dpy || surface == VA_INVALID_SURFACE || !out || !hold) {
        if (err) *err = "null argument";
        return false;
    }
    VADRMPRIMESurfaceDescriptor desc{};
    /* Read-only composed-or-separated: the flatten accepts both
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
    auto* hold_d = new (std::nothrow) DmabufHoldImpl();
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
