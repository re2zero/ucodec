// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* FFmpeg object RAII helpers + shared misc utilities (internal). */
#ifndef UCODEC_SRC_COMMON_FFMPEG_UTIL_H
#define UCODEC_SRC_COMMON_FFMPEG_UTIL_H

#include "ucodec/ucodec.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/opt.h>
#include <va/va.h>
}

#include <cassert>

#include <memory>
#include <string>

namespace ucodec {
namespace ff {

struct AvCodecContextDeleter {
    void operator()(AVCodecContext* p) const {
        if (p) avcodec_free_context(&p);
    }
};
struct AvFrameDeleter {
    void operator()(AVFrame* p) const { if (p) av_frame_free(&p); }
};
struct AvPacketDeleter {
    void operator()(AVPacket* p) const { if (p) av_packet_free(&p); }
};
struct AvBufferRefDeleter {
    void operator()(AVBufferRef* p) const { av_buffer_unref(&p); }
};
struct AvBsfDeleter {
    void operator()(AVBSFContext* p) const { if (p) av_bsf_free(&p); }
};

/* E3 va_drmio hold: the exported dma-buf fds live exactly as long as
 * the decoder's callback scope (the concrete type carries the fds). */
struct DmabufHold {
    virtual ~DmabufHold() = default;
};
using DmabufHoldPtr = std::unique_ptr<DmabufHold>;

using CodecCtxPtr = std::unique_ptr<AVCodecContext, AvCodecContextDeleter>;
using FramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using PacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;
using BufferRefPtr = std::unique_ptr<AVBufferRef, AvBufferRefDeleter>;
using BsfPtr = std::unique_ptr<AVBSFContext, AvBsfDeleter>;

inline FramePtr make_frame() { return FramePtr(av_frame_alloc()); }
inline PacketPtr make_packet() { return PacketPtr(av_packet_alloc()); }

/* av_err2str is not thread-safe (compound literal); use a local buffer. */
std::string err2str(int err);

/* get_format callback for the generic-hwaccel decode path (VAAPI): accept
 * only AV_PIX_FMT_VAAPI, hard-fail otherwise. Without this libavcodec's
 * default format negotiation silently falls back to software frames when
 * the driver lacks the profile, which would fake a working hw path. */
inline AVPixelFormat require_vaapi_pixfmt(AVCodecContext*,
                                          const AVPixelFormat* fmts) {
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_VAAPI) return *p;
    return AV_PIX_FMT_NONE;
}

/* Spec §2 invariant 3 gate: while a DMABUF-output callback is in scope,
 * any hwdownload is a forbidden implicit transfer. Debug builds assert;
 * release builds fail the call loudly instead of silently downloading. */
inline bool& hwdownload_forbidden() {
    static thread_local bool forbidden = false;
    return forbidden;
}

inline int hw_transfer(AVFrame* dst, const AVFrame* src, int flags) {
    assert(!hwdownload_forbidden() && "implicit hwdownload in DMABUF mode");
    if (hwdownload_forbidden()) return AVERROR(EPERM);
    return av_hwframe_transfer_data(dst, src, flags);
}

} // namespace ff

/* Map a hardware frame (AV_PIX_FMT_VAAPI) to DRM_PRIME and fill the public
 * descriptor. Multi-object / multi-layer exports (not produced by any
 * known driver) cannot be expressed by ucodec_dmabuf_frame's single fd and
 * are rejected with a reason. The mapped frame must outlive the consumer
 * of `out` - hold it (RAII) until the callback returns, then drop it to
 * close the fd. */
bool export_dmabuf_frame(const AVFrame* hw, ucodec_dmabuf_frame* out,
                         ff::DmabufHoldPtr* hold, std::string* err);

/* E5 va_drmio at the VA-surface level: the direct decoder's own
 * display/surface pair, same flatten + hold semantics. */
bool export_dmabuf_surface(VADisplay dpy, VASurfaceID surface, int width,
                           int height, ucodec_dmabuf_frame* out,
                           ff::DmabufHoldPtr* hold, std::string* err);

/* Import a ucodec_dmabuf_frame (encoder input, S4) into a VAAPI frames
 * context zero-copy: a crafted single-object NV12 DRM_PRIME source frame
 * is mapped through libavutil's per-frame DRM->VAAPI import (vaapi_map_
 * from_drm -> vaCreateSurfaces; validated on r600, no derived pool needed).
 * The source descriptor is heap-owned by buf[0] because ff_hwframe_map_
 * create refs the source frame and av_frame_ref() cannot ref a
 * non-refcounted HWACCEL frame. NV12 with all planes in one dma-buf only;
 * the mapped VA surface dies with the returned frame. */
ucodec_status import_dmabuf_frame(const ff::BufferRefPtr& frames,
                                  const ucodec_dmabuf_frame* in,
                                  ff::FramePtr* out, std::string* err);

/* UCODEC_FMT_* <-> AVPixelFormat. Returns AV_PIX_FMT_NONE on no mapping. */
int avpixfmt_from_ucodec_fmt(int ucodec_fmt);   /* AVPixelFormat as int */
int ucodec_fmt_from_avpixfmt(int avpix_fmt);    /* UCODEC_FMT_* or 0    */

} // namespace ucodec

#endif
