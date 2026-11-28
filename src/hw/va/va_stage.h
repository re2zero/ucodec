// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Shared VAAPI decode staging (E5d): surface format selection by bit
 * depth and the surface -> RAM download used by the direct decoders.
 * The 8-bit face is NV12 (1 byte/sample, interleaved UV); the 10-bit
 * face is P010 (2 bytes/sample, 10 bits in the high bits, interleaved
 * UV) - the two shapes the removed FFmpeg hwcontext delivered, kept so
 * the public frames match the historical wrapper's layouts.
 *
 * Surface attributes: the driver picks the exact tiling from the
 * (rt_format, fourcc) pair; VA_RT_FORMAT_YUV420_10 + VA_FOURCC_P010 is
 * the iHD shape recorded in DESIGN-ENGINES section 5.14. */
#ifndef UCODEC_SRC_HW_VA_VA_STAGE_H
#define UCODEC_SRC_HW_VA_VA_STAGE_H

#include "ucodec/ucodec.h"

#include <va/va.h>

#include <cstring>
#include <string>
#include <vector>

namespace ucodec {
namespace va_stage {

/* Bytes per sample for the staged layout (NV12 vs P010). */
inline int bytes_per_sample(int bpp) { return bpp > 8 ? 2 : 1; }

inline unsigned rt_format_for_bpp(int bpp) {
    return bpp > 8 ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
}

inline unsigned fourcc_for_bpp(int bpp) {
    return bpp > 8 ? VA_FOURCC_P010 : VA_FOURCC_NV12;
}

inline int public_fmt_for_bpp(int bpp) {
    return bpp > 8 ? UCODEC_FMT_P010 : UCODEC_FMT_NV12;
}

/* The VAImageFormat to create the download image with. Drivers differ
 * in the bits_per_pixel they advertise; vaQueryImageFormats is the
 * authority (FFmpeg hwcontext does the same fourcc match). The
 * fallback is the value the 8-bit path has always used. */
inline VAImageFormat image_format_for(VADisplay dpy, int bpp) {
    const unsigned want = fourcc_for_bpp(bpp);
    VAImageFormat out{};
    out.fourcc = want;
    out.byte_order = VA_LSB_FIRST;
    out.bits_per_pixel = bpp > 8 ? 24 : 12;
    int n = vaMaxNumImageFormats(dpy);
    if (n <= 0) return out;
    std::vector<VAImageFormat> formats(static_cast<size_t>(n));
    if (vaQueryImageFormats(dpy, formats.data(), &n) != VA_STATUS_SUCCESS)
        return out;
    for (int i = 0; i < n; ++i) {
        if (formats[static_cast<size_t>(i)].fourcc == want) {
            VAImageFormat f = formats[static_cast<size_t>(i)];
            f.byte_order = VA_LSB_FIRST;
            return f;
        }
    }
    return out;
}

/* Surface -> RAM staging: copies the display region into the caller's
 * buffer with a 64-byte aligned stride and fills the public frame
 * descriptor. data[0] = Y (h rows), data[1] = interleaved UV (h/2
 * rows); linesize is in bytes. */
inline bool download(VADisplay dpy, VASurfaceID surface, int bpp, int w,
                     int h, VAImage* image, bool* image_ready,
                     std::vector<uint8_t>* ram, int* stride_out,
                     ucodec_frame* out, std::string* err) {
    if (w <= 0 || h <= 0) {
        if (err) *err = "invalid frame geometry";
        return false;
    }
    const int bps = bytes_per_sample(bpp);
    if (!*image_ready) {
        VAImageFormat fmt = image_format_for(dpy, bpp);
        if (vaCreateImage(dpy, &fmt, w, h, image) != VA_STATUS_SUCCESS ||
            image->image_id == VA_INVALID_ID) {
            if (err) *err = "vaCreateImage failed";
            return false;
        }
        *image_ready = true;
    }
    if (vaGetImage(dpy, surface, 0, 0, static_cast<unsigned>(w),
                   static_cast<unsigned>(h), image->image_id) !=
        VA_STATUS_SUCCESS) {
        if (err) *err = "vaGetImage failed";
        return false;
    }
    void* mapped = nullptr;
    if (vaMapBuffer(dpy, image->buf, &mapped) != VA_STATUS_SUCCESS) {
        if (err) *err = "vaMapBuffer(image) failed";
        return false;
    }
    const int stride = ((w * bps) + 63) & ~63;
    const size_t need = static_cast<size_t>(stride) * h * 3 / 2;
    if (ram->size() < need) ram->resize(need);
    const int row_bytes = w * bps;
    const uint8_t* src_y =
        static_cast<const uint8_t*>(mapped) + image->offsets[0];
    const uint8_t* src_uv =
        static_cast<const uint8_t*>(mapped) + image->offsets[1];
    uint8_t* dst_y = ram->data();
    uint8_t* dst_uv = dst_y + static_cast<size_t>(stride) * h;
    for (int row = 0; row < h; ++row)
        std::memcpy(dst_y + static_cast<size_t>(row) * stride,
                    src_y + static_cast<size_t>(row) * image->pitches[0],
                    static_cast<size_t>(row_bytes));
    for (int row = 0; row < h / 2; ++row)
        std::memcpy(dst_uv + static_cast<size_t>(row) * stride,
                    src_uv + static_cast<size_t>(row) * image->pitches[1],
                    static_cast<size_t>(row_bytes));
    vaUnmapBuffer(dpy, image->buf);
    out->data[0] = dst_y;
    out->data[1] = dst_uv;
    out->linesize[0] = stride;
    out->linesize[1] = stride;
    out->format = public_fmt_for_bpp(bpp);
    out->width = w;
    out->height = h;
    *stride_out = stride;
    return true;
}

} // namespace va_stage
} // namespace ucodec

#endif /* UCODEC_SRC_HW_VA_VA_STAGE_H */
