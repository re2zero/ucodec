// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "probe.h"

#include "../decode/decoder_impl.h"
#include "codec_table.h"
#include "ffmpeg_util.h"
#include "probe_cuda.h"
#include "uc_log.h"

extern "C" {
#include <va/va.h>
#include <va/va_drm.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

namespace ucodec {

namespace {

/* Env helpers: read once per process so tests can rely on stability. */
bool env_flag(const char* name) {
    const char* v = ::getenv(name);
    return v && *v && std::strcmp(v, "0") != 0;
}

std::string env_str(const char* name) {
    const char* v = ::getenv(name);
    return v ? std::string(v) : std::string();
}

/* Enumerate /dev/dri/renderD*, numerically sorted. */
std::vector<std::string> enumerate_render_nodes() {
    std::vector<std::string> nodes;
    DIR* dir = ::opendir("/dev/dri");
    if (!dir) return nodes;
    while (struct dirent* de = ::readdir(dir)) {
        std::string name(de->d_name);
        if (name.compare(0, 7, "renderD") == 0) {
            char* end = nullptr;
            long n = std::strtol(name.c_str() + 7, &end, 10);
            if (end && *end == '\0' && n >= 0)
                nodes.push_back("/dev/dri/" + name);
        }
    }
    ::closedir(dir);
    std::sort(nodes.begin(), nodes.end()); /* renderD128 < renderD129 ... */
    return nodes;
}

/* vaInitialize on a node. Returns true and fills driver string. */
bool try_va_init(const std::string& node, std::string* driver) {
    int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ULOG_DEBUG("probe: open %s failed: %s", node.c_str(), std::strerror(errno));
        return false;
    }
    VADisplay va = vaGetDisplayDRM(fd);
    if (!va) {
        ULOG_DEBUG("probe: vaGetDisplayDRM(%s) returned NULL", node.c_str());
        ::close(fd);
        return false;
    }
    int major = 0, minor = 0;
    VAStatus st = vaInitialize(va, &major, &minor);
    if (st != VA_STATUS_SUCCESS) {
        ULOG_DEBUG("probe: vaInitialize(%s) failed: %d", node.c_str(), st);
        /* vaTerminate on a failed init is legal and frees the display +
         * driver contexts libva already allocated (verified with ASan on
         * libva 2.22: without it 880 bytes leak on every failed node) */
        vaTerminate(va);
        ::close(fd);
        return false;
    }
    const char* drv = vaQueryVendorString(va);
    driver->assign(drv ? drv : "");
    ULOG_INFO("probe: VAAPI up on %s (va %d.%d, driver: %s)", node.c_str(),
              major, minor, driver->c_str());
    vaTerminate(va);
    ::close(fd);
    return true;
}

/* ---- FFmpeg trials ------------------------------------------------- */

ff::BufferRefPtr make_vaapi_device(const char* node) {
    AVBufferRef* dev = nullptr;
    int err = av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_VAAPI, node, nullptr, 0);
    if (err < 0 || !dev) {
        ULOG_DEBUG("probe: av_hwdevice_ctx_create(%s): %s", node,
                   ff::err2str(err < 0 ? err : AVERROR_UNKNOWN).c_str());
        return nullptr;
    }
    return ff::BufferRefPtr(dev);
}

bool trial_encode(const char* node, const char* encoder_name, int size) {
    ff::BufferRefPtr dev = make_vaapi_device(node);
    if (!dev) return false;

    ff::BufferRefPtr frames(av_hwframe_ctx_alloc(dev.get()));
    if (!frames) return false;
    auto* fi = reinterpret_cast<AVHWFramesContext*>(frames->data);
    fi->format = AV_PIX_FMT_VAAPI;
    fi->sw_format = AV_PIX_FMT_NV12;
    fi->width = size;
    fi->height = size;
    if (av_hwframe_ctx_init(frames.get()) < 0) return false;

    const AVCodec* codec = avcodec_find_encoder_by_name(encoder_name);
    if (!codec) return false;
    ff::CodecCtxPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) return false;
    ctx->time_base = {1, 25};
    ctx->framerate = {25, 1};
    ctx->width = size;
    ctx->height = size;
    ctx->pix_fmt = AV_PIX_FMT_VAAPI;
    ctx->sw_pix_fmt = AV_PIX_FMT_NV12;
    ctx->bit_rate = 200000;
    ctx->hw_frames_ctx = av_buffer_ref(frames.get());
    if (!ctx->hw_frames_ctx) return false;
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return false;

    /* one NV12 software frame -> hw frame -> encoder */
    ff::FramePtr sw(av_frame_alloc());
    sw->format = AV_PIX_FMT_NV12;
    sw->width = size;
    sw->height = size;
    if (av_frame_get_buffer(sw.get(), 32) < 0) return false;
    av_frame_make_writable(sw.get());
    /* fill with grey */
    std::memset(sw->data[0], 0x80,
                static_cast<size_t>(sw->linesize[0]) * size);
    std::memset(sw->data[1], 0x80,
                static_cast<size_t>(sw->linesize[1]) * (size / 2));

    ff::FramePtr hw(av_frame_alloc());
    if (av_hwframe_get_buffer(frames.get(), hw.get(), 0) < 0) return false;
    if (av_hwframe_transfer_data(hw.get(), sw.get(), 0) < 0) return false;
    hw->pict_type = AV_PICTURE_TYPE_NONE;
    hw->pts = 0;

    if (avcodec_send_frame(ctx.get(), hw.get()) < 0) return false;
    if (avcodec_send_frame(ctx.get(), nullptr) < 0) return false;

    ff::PacketPtr pkt(av_packet_alloc());
    int got = 0;
    while (true) {
        int err = avcodec_receive_packet(ctx.get(), pkt.get());
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
        if (err < 0) return false;
        ++got;
    }
    return got > 0;
}

/* E5a/E5b/E5c: the h264/hevc/vp9 decode trials ride the direct
 * decoders (production va-slot path) - the probe must measure what
 * will actually run (the B1 lesson: libavcodec's negotiation can fake
 * a capability). av1 keeps the wrapper trial until its evaluation
 * lands. */
bool trial_decode_direct(const char* codec, const char* node,
                         const unsigned char* annexb, unsigned int len) {
    DecConfig cfg;
    cfg.codec = codec;
    cfg.output = UCODEC_OUTPUT_RAM;
    std::unique_ptr<IDecoderImpl> dec =
        std::strcmp(codec, "h264") == 0
            ? create_vah264_decoder(cfg, node, nullptr)
        : std::strcmp(codec, "hevc") == 0
            ? create_vahevc_decoder(cfg, node, nullptr)
            : create_vavp9_decoder(cfg, node, nullptr);
    if (!dec) return false;
    int frames = 0;
    FrameCb cb;
    cb.ram = [](const ucodec_frame*, void* user) {
        ++*static_cast<int*>(user);
    };
    cb.user = &frames;
    dec->decode(annexb, static_cast<int>(len), 0, cb);
    dec->flush(cb);
    return frames > 0;
}

/* VAAPI decode goes through the generic hwaccel path: the *software*
 * decoder + hw_device_ctx (there is no h264_vaapi named decoder in
 * libavcodec - VAAPI is not nvdec/cuvid). Output frames are VA surfaces;
 * counting them is enough for the probe. */
bool trial_decode(const char* node, AVCodecID codec_id,
                  const unsigned char* annexb, unsigned int len) {
    ff::BufferRefPtr dev = make_vaapi_device(node);
    if (!dev) return false;

    const AVCodec* codec = avcodec_find_decoder(codec_id);
    if (!codec) return false;
    ff::CodecCtxPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) return false;
    ctx->hw_device_ctx = av_buffer_ref(dev.get());
    if (!ctx->hw_device_ctx) return false;
    /* hw surfaces or nothing: no silent software decode in the probe.
     * The get_format callback returning NONE does not fail anything -
     * libavcodec falls back to the first (software) format of the list,
     * and get_format only runs when the FIRST packet is decoded, never
     * at open. Caught live on iHD: find_decoder(AV1) hands back
     * libdav1d, which has no vaapi format at all, and the trial would
     * have counted software frames as a VAAPI capability. The
     * post-decode pix_fmt check is the real gate. */
    ctx->get_format = ff::require_vaapi_pixfmt;
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return false;

    ff::PacketPtr pkt(av_packet_alloc());
    ff::FramePtr frame(av_frame_alloc());

    /* Copy the embedded Annex-B chunk into a refcounted packet buffer;
     * av_packet_from_data would take ownership and av_free() the static
     * array, so use av_new_packet + memcpy. */
    if (av_new_packet(pkt.get(), static_cast<int>(len)) < 0) return false;
    std::memcpy(pkt->data, annexb, len);
    int err = avcodec_send_packet(ctx.get(), pkt.get());
    if (err < 0) return false;
    avcodec_send_packet(ctx.get(), nullptr);

    int frames = 0;
    while (true) {
        err = avcodec_receive_frame(ctx.get(), frame.get());
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
        if (err < 0) return false;
        ++frames;
    }
    /* Negotiation result of the first packet: anything but VAAPI means
     * software frames under a hw badge - not a capability. */
    return frames > 0 && ctx->pix_fmt == AV_PIX_FMT_VAAPI;
}

} // namespace

void run_hw_trials(const char* render_node, ucodec_probe_result* pub,
                   std::string* reason) {
    for (int i = 0; i < codec_table_size(); ++i) {
        const CodecDesc* d = &codec_table()[i];
        ucodec_codec_caps* caps = &pub->codec_caps[i];

        caps->vaapi_enc = (d->vaapi_encoder &&
                           trial_encode(render_node, d->vaapi_encoder,
                                        d->vaapi_trial_size))
                              ? 1
                              : 0;
        ULOG_INFO("probe: trial encode %s on %s: %s", d->vaapi_encoder,
                  render_node, caps->vaapi_enc ? "ok" : "fail");
        if (reason)
            *reason += std::string("trial-enc-") + d->name + "=" +
                       (caps->vaapi_enc ? "ok" : "fail") + ";";

        /* h264/hevc/vp9: the direct decoder trial (production path);
         * the rest: the wrapper trial until their direct decoders
         * land. */
        const bool direct_family =
            std::strcmp(d->name, "h264") == 0 ||
            std::strcmp(d->name, "hevc") == 0 ||
            std::strcmp(d->name, "vp9") == 0;
        const bool dec_ok =
            d->trial_stream && d->trial_stream_len > 0 &&
            (direct_family
                 ? trial_decode_direct(d->name, render_node,
                                       d->trial_stream,
                                       d->trial_stream_len)
                 : trial_decode(render_node, d->av_codec_id,
                                d->trial_stream, d->trial_stream_len));
        caps->vaapi_dec = dec_ok ? 1 : 0;
        ULOG_INFO("probe: trial decode %s/vaapi on %s: %s", d->name,
                  render_node, caps->vaapi_dec ? "ok" : "fail");
        if (reason)
            *reason += std::string("trial-dec-") + d->name + "=" +
                       (caps->vaapi_dec ? "ok" : "fail") + ";";
    }
}

const ProbeDetail& probe_cached() {
    static ProbeDetail detail;
    static std::once_flag once;
    std::call_once(once, [] {
        ProbeDetail& d = detail;
        d.pub.has_vaapi = 0;
        d.pub.has_nvenc = 0; /* S2 optional */
        d.pub.has_nvdec = 0;
        d.pub.render_node[0] = '\0';
        d.pub.va_driver[0] = '\0';
        /* Matrix skeleton: every codec row gets a named entry up front so
         * callers iterate without a has-hw precheck; bits stay 0 until a
         * trial (or a stub build) leaves them at "not verified". */
        d.pub.n_codec_caps = codec_table_size();
        for (int i = 0; i < d.pub.n_codec_caps; ++i)
            std::snprintf(d.pub.codec_caps[i].codec,
                          sizeof(d.pub.codec_caps[i].codec), "%s",
                          codec_table()[i].name);

        d.forced_no_hw = env_flag("UCODEC_FORCE_NO_HW");
        d.forced_hw_fail = env_flag("UCODEC_FORCE_HW_FAIL");

        if (d.forced_no_hw) {
            d.reason = "forced-no-hw (UCODEC_FORCE_NO_HW)";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }

        if (d.forced_hw_fail) {
            /* Simulate: render node present, vaInitialize ok, but every
             * trial encode/decode fails (broken driver). Machine-
             * independent so the three-state fallback tests run
             * everywhere. */
            std::string node = env_str("UCODEC_RENDER_NODE");
            if (node.empty()) node = "/dev/dri/renderD128";
            std::snprintf(d.pub.render_node, sizeof(d.pub.render_node), "%s",
                          node.c_str());
            d.pub.has_vaapi = 1;
            d.reason = "forced-hw-fail (UCODEC_FORCE_HW_FAIL)";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }

        /* Node selection: env override first, then enumeration. */
        std::vector<std::string> nodes;
        std::string override_node = env_str("UCODEC_RENDER_NODE");
        if (!override_node.empty()) {
            if (override_node == "none") {
                d.reason = "no render node (UCODEC_RENDER_NODE=none)";
                ULOG_INFO("probe: %s", d.reason.c_str());
                return;
            }
            nodes.push_back(override_node);
        } else {
            nodes = enumerate_render_nodes();
        }
        if (nodes.empty()) {
            d.reason = "no /dev/dri/renderD* present";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }

        for (const auto& node : nodes) {
            std::string driver;
            if (!try_va_init(node, &driver)) {
                d.reason += "vaInitialize(" + node + ")=fail;";
                continue;
            }
            /* First node with working VAAPI wins. */
            std::snprintf(d.pub.render_node, sizeof(d.pub.render_node), "%s",
                          node.c_str());
            std::snprintf(d.pub.va_driver, sizeof(d.pub.va_driver), "%s",
                          driver.c_str());
            d.pub.has_vaapi = 1;
            d.reason += "vaapi-up(" + node + ");";
            break;
        }

        /* CUDA trials run regardless of the VAAPI outcome: NVIDIA-only
         * machines expose /dev/dri/renderD* yet have no VAAPI driver,
         * and an NVIDIA NVENC build must still find its device. Skipped
         * by the forced-no-hw / forced-hw-fail / node=none paths above
         * (those early returns model "no GPU" / "all hw broken"). */
        run_cuda_trials(&d.pub, &d.reason);

        if (!d.pub.has_vaapi) {
            d.reason += "no VAAPI-capable render node";
            ULOG_INFO("probe: %s", d.reason.c_str());
            return;
        }

        run_hw_trials(d.pub.render_node, &d.pub, &d.reason);
    });
    return detail;
}

} // namespace ucodec

extern "C" ucodec_status ucodec_probe(ucodec_probe_result* out) {
    if (!out) return UCODEC_ERR_INVALID_ARG;
    const ucodec::ProbeDetail& d = ucodec::probe_cached();
    *out = d.pub; /* POD copy */
    return UCODEC_OK;
}

extern "C" const char* ucodec_probe_last_reason(void) {
    /* probe_cached() is immutable after first call; the pointer stays
     * valid for the process lifetime. */
    return ucodec::probe_cached().reason.c_str();
}
