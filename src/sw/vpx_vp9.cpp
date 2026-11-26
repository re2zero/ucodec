// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct libvpx VP9 engine (E2, DESIGN-ENGINES.md section 5): encoder
 * + decoder bound to upstream libvpx. Fills the "vpx-vp9" chain slot;
 * the libavcodec wrapper that used to back the ff-vp9 comparison engine
 * was removed in 0.3.0.
 *
 * Encoder config = vpx defaults + the historical wrapper's effective
 * shape (n6.1 libvpxenc.c): timebase 1/fps, target bitrate kbps,
 * kf_max_dist = the session GOP, threads = UCODEC_ENC_THREADS or cpu
 * count, VP8E_SET_CPUUSED = 8 (low latency) / 4 (recording), deadline
 * realtime/good per the codec row's option lists. Decoder = vpx
 * defaults + threads, NULL-decode drains (libvpxdec.c shape).
 *
 * P1-2 bitrate retarget: vpx_codec_enc_config_set() applies
 * rc_target_bitrate in place (measured 2026-11-25: the next window
 * follows the new target, pts/DPB continue, no forced key frame).
 *
 * Decoder PTS (TD-14/P0-3b): vpx_image_t carries no timestamp, so the
 * adapter numbers the frames of each decode() call itself: the k-th
 * displayed frame of a packet carries pts + k. Superframes (several
 * displayable subframes) and show_existing_frame (a held picture shown
 * in this packet's display slot) both fall out of that rule, and it is
 * the same rule the VA adapter applies from its own subframe parse.
 * The packet is pre-split with the host superframe parser before it
 * reaches libvpx - the decoder has one output slot per call and would
 * silently drop every visible frame but the last of a superframe. */
#include "../encode/encoder_impl.h"
#include "../decode/decoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"
#include "../parse/vp9_frame.h"

#include <vpx/vpx_encoder.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>

#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <string>
#include <vector>

namespace ucodec {

namespace {

/* The wrapper's thread resolution (libvpxenc.c/libvpxdec.c):
 * UCODEC_ENC_THREADS wins, else cpu count, capped like the wrapper. */
int vpx_threads() {
    int n = 0;
    if (const char* t = ::getenv("UCODEC_ENC_THREADS")) n = ::atoi(t);
    if (n > 0) return n;
    long cpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    return cpus > 0 ? static_cast<int>(cpus) : 1;
}

/* ---------------- encoder ---------------- */

class VpxVp9Encoder final : public IEncoderImpl {
public:
    explicit VpxVp9Encoder(const EncConfig& cfg)
        : cfg_(cfg), bitrate_(cfg.bitrate) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "vp9") {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "vpx engine serves vp9 only");
        }
        if (cfg_.bit_depth != 8) {
            /* P1-5c (VP9 Profile2 encode via VPX_IMG_FMT_I42016) is not
             * landed: refuse the depth instead of encoding 8-bit. */
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "vpx engine encodes 8-bit vp9 only (P1-5c not "
                        "implemented)");
        }
        vpx_codec_err_t err = vpx_codec_enc_config_default(
            vpx_codec_vp9_cx(), &enccfg_, 0);
        if (err != VPX_CODEC_OK) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        std::string("enc_config_default: ") +
                            vpx_codec_err_to_string(err));
        }
        enccfg_.g_w = static_cast<unsigned int>(cfg_.width);
        enccfg_.g_h = static_cast<unsigned int>(cfg_.height);
        enccfg_.g_timebase.num = 1;
        enccfg_.g_timebase.den = static_cast<unsigned int>(cfg_.fps);
        enccfg_.g_threads = vpx_threads();
        enccfg_.rc_target_bitrate =
            static_cast<unsigned int>(kbps(cfg_.bitrate)); /* kbps */
        enccfg_.kf_max_dist = static_cast<unsigned int>(
            cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10);
        /* P1-1 measured: libvpx's default g_lag_in_frames (25) applies
         * even under the realtime deadline - a low-latency session
         * withheld its first five packets until flush, so a keyframe
         * request surfaced only behind the buffered frames. Low latency
         * means one packet per submitted frame (the x264/x265
         * zerolatency shape); recording keeps libvpx's default lag for
         * quality. */
        if (cfg_.low_latency) enccfg_.g_lag_in_frames = 0;
        deadline_ = cfg_.low_latency ? VPX_DL_REALTIME : VPX_DL_GOOD_QUALITY;
        cpu_used_ = cfg_.low_latency ? 8 : 4;

        if (vpx_codec_enc_init(&encoder_, vpx_codec_vp9_cx(), &enccfg_,
                               0) != VPX_CODEC_OK) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        std::string("vpx_codec_enc_init: ") +
                            vpx_codec_error_detail(&encoder_));
        }
        vpx_codec_control(&encoder_, VP8E_SET_CPUUSED, cpu_used_);
        return UCODEC_OK;
    }

    ~VpxVp9Encoder() override { vpx_codec_destroy(&encoder_); }

    bool accepts_format(int fmt) const override {
        return fmt == UCODEC_FMT_YUV420P; /* libvpx I420 input */
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (!accepts_format(frame->format)) {
            err_ = "vpx encoder does not accept input format";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width % 2 || cfg_.height % 2) {
            err_ = "vpx encoder requires even dimensions (i420)";
            return UCODEC_ERR_INVALID_ARG;
        }

        vpx_image_t img{};
        if (!vpx_img_wrap(&img, VPX_IMG_FMT_I420, cfg_.width, cfg_.height, 1,
                          reinterpret_cast<unsigned char*>(1))) {
            err_ = "vpx_img_wrap failed";
            return UCODEC_ERR_SW_FAILED;
        }
        img.planes[VPX_PLANE_Y] = frame->data[0];
        img.planes[VPX_PLANE_U] = frame->data[1];
        img.planes[VPX_PLANE_V] = frame->data[2];
        img.stride[VPX_PLANE_Y] = frame->linesize[0];
        img.stride[VPX_PLANE_U] = frame->linesize[1];
        img.stride[VPX_PLANE_V] = frame->linesize[2];
        /* P1-1: VPX_EFLAG_FORCE_KF (vpx_encoder.h) makes this submitted
         * picture the key frame of its GOP; VP8_EFLAG_* are the decoder
         * flags and do not exist in this API surface. Consumed only
         * after libvpx accepted the picture. */
        const bool force_key = pending_keyframes_ != 0;
        const long flags = force_key ? VPX_EFLAG_FORCE_KF : 0;
        if (vpx_codec_encode(&encoder_, &img, static_cast<int64_t>(frame->pts),
                             1, flags, deadline_) != VPX_CODEC_OK) {
            err_ = std::string("vpx_codec_encode: ") +
                   vpx_codec_error_detail(&encoder_);
            ULOG_DEBUG("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        if (force_key) --pending_keyframes_;
        return drain(cb, user);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        if (vpx_codec_encode(&encoder_, nullptr, 0, 1, 0, deadline_) !=
            VPX_CODEC_OK) {
            err_ = "vpx_codec_encode(EOF) failed";
            return UCODEC_ERR_SW_FAILED;
        }
        return drain(cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "vpx-vp9"; }
    const std::string& last_error() const override { return err_; }

    ucodec_status request_keyframe() override {
        ++pending_keyframes_;
        return UCODEC_OK;
    }

    ucodec_status set_bitrate(int64_t bps) override {
        if (bps == bitrate_) return UCODEC_OK;
        const unsigned int old_kbps = enccfg_.rc_target_bitrate;
        enccfg_.rc_target_bitrate = static_cast<unsigned int>(kbps(bps));
        const vpx_codec_err_t err =
            vpx_codec_enc_config_set(&encoder_, &enccfg_);
        if (err != VPX_CODEC_OK) {
            enccfg_.rc_target_bitrate = old_kbps;
            err_ = std::string("vpx_codec_enc_config_set: ") +
                   vpx_codec_err_to_string(err);
            ULOG_WARN("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        bitrate_ = bps;
        return UCODEC_OK;
    }

private:
    static int64_t kbps(int64_t bps) {
        return bps / 1000 > 0 ? bps / 1000 : 1; /* libvpx field is kbit/s */
    }

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("vpx-direct: %s", msg.c_str());
        return st;
    }

    ucodec_status drain(PacketCb cb, void* user) {
        vpx_codec_iter_t iter = nullptr;
        while (const vpx_codec_cx_pkt_t* pkt =
                   vpx_codec_get_cx_data(&encoder_, &iter)) {
            if (pkt->kind != VPX_CODEC_CX_FRAME_PKT) continue;
            if (!pkt->data.frame.sz) continue;
            const int64_t pts = static_cast<int64_t>(pkt->data.frame.pts);
            const bool key = (pkt->data.frame.flags & VPX_FRAME_IS_KEY) != 0;
            if (cb)
                cb(static_cast<const uint8_t*>(pkt->data.frame.buf),
                   static_cast<int>(pkt->data.frame.sz), pts, pts,
                   key ? 1 : 0, user);
        }
        return UCODEC_OK;
    }

    EncConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    vpx_codec_ctx_t encoder_{};
    vpx_codec_enc_cfg_t enccfg_{};
    unsigned long deadline_ = 0; /* VPX_DL_* */
    int cpu_used_ = 4;
    int64_t bitrate_ = 0;            /* target the live config carries */
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    std::string err_;
};

/* ---------------- decoder ---------------- */

class VpxVp9Decoder final : public IDecoderImpl {
public:
    explicit VpxVp9Decoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        if (cfg_.codec != "vp9") {
            err_ = "vpx engine serves vp9 only";
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }
        vpx_codec_dec_cfg_t deccfg{};
        deccfg.threads = static_cast<unsigned int>(vpx_threads());
        if (vpx_codec_dec_init(&decoder_, vpx_codec_vp9_dx(), &deccfg, 0) !=
            VPX_CODEC_OK) {
            err_ = "vpx_codec_dec_init failed";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        return UCODEC_OK;
    }

    ~VpxVp9Decoder() override { vpx_codec_destroy(&decoder_); }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (!cb.ram) return UCODEC_OK;
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        /* Split the packet's superframe ourselves and feed one subframe
         * per libvpx call: its decoder keeps a single output slot per
         * decode call, so handing it a superframe with several VISIBLE
         * frames silently drops all but the last (measured: a
         * two-visible-frame superframe returns only the second picture;
         * the vp9_superframe_split_bsf exists in the wrapper world for
         * exactly this reason). Hidden frames and show_existing frames
         * feed the same way - hidden ones display nothing and the
         * show_existing one displays here.
         *
         * Display-time PTS (TD-14/P0-3b): the k-th frame the packet
         * displays carries pts + k. That covers superframes and
         * show_existing_frame with the rule the VA adapter applies; the
         * held slot's own pts is NOT used (vp90-2-10 measured: it
         * yields duplicates and a backwards step, see
         * src/hw/va/va_dec_vp9.cpp). */
        std::vector<parse::Vp9Subframe> frames;
        if (parse::split_vp9_frames(data, size, &frames) == 0) {
            err_ = "malformed vp9 superframe index";
            ULOG_DEBUG("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        call_pts_ = pts;
        call_out_ = 0;
        for (const parse::Vp9Subframe& sf : frames) {
            const ucodec_status st =
                feed_and_drain(data + sf.offset,
                               static_cast<unsigned int>(sf.size), cb);
            if (st != UCODEC_OK) return st;
        }
        return UCODEC_OK;
    }

    ucodec_status flush(const FrameCb& cb) override {
        if (!cb.ram) return UCODEC_OK;
        /* NULL decode = EOS marker: buffered frames drain below,
         * continuing the last packet's display sequence. */
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        return feed_and_drain(nullptr, 0, cb);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "vpx-vp9"; }
    const std::string& last_error() const override { return err_; }

private:
    ucodec_status feed_and_drain(const uint8_t* data, unsigned int size,
                                 const FrameCb& cb) {
        if (vpx_codec_decode(&decoder_, data, size, nullptr, 0) !=
            VPX_CODEC_OK) {
            err_ = std::string("vpx_codec_decode: ") +
                   vpx_codec_error_detail(&decoder_);
            ULOG_DEBUG("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        vpx_codec_iter_t iter = nullptr;
        while (const vpx_image_t* img =
                   vpx_codec_get_frame(&decoder_, &iter)) {
            /* A picture the public face cannot represent is a permanent
             * stream-shape verdict, never a silently dropped frame: the
             * decode call fails and the chain machine (P1-4) sees the
             * engine refusal (TD-31). */
            const ucodec_status st =
                deliver(img, call_pts_ + call_out_++, cb);
            if (st != UCODEC_OK) return st;
        }
        return UCODEC_OK;
    }

    ucodec_status deliver(const vpx_image_t* img, int64_t pts,
                          const FrameCb& cb) {
        /* 10-bit streams (Profile 2) come back as I42016: same planar
         * layout with 16-bit samples in the low bits - the
         * UCODEC_FMT_YUV420P10 face. */
        const bool ten_bit =
            (img->fmt & VPX_IMG_FMT_HIGHBITDEPTH) != 0;
        const int base_fmt =
            static_cast<int>(img->fmt) & ~VPX_IMG_FMT_HIGHBITDEPTH;
        if (base_fmt != VPX_IMG_FMT_I420) {
            shape_unsupported_ = true; /* permanent stream verdict (TD-31) */
            err_ = "vpx direct: I420 8/10-bit output only (stream shape "
                   "outside the direct decode contract)";
            ULOG_WARN("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        ucodec_frame out{};
        out.data[0] = img->planes[VPX_PLANE_Y];
        out.linesize[0] = static_cast<int>(img->stride[VPX_PLANE_Y]);
        out.data[1] = img->planes[VPX_PLANE_U];
        out.linesize[1] = static_cast<int>(img->stride[VPX_PLANE_U]);
        out.data[2] = img->planes[VPX_PLANE_V];
        out.linesize[2] = static_cast<int>(img->stride[VPX_PLANE_V]);
        out.format =
            ten_bit ? UCODEC_FMT_YUV420P10 : UCODEC_FMT_YUV420P;
        out.width = static_cast<int>(img->d_w);
        out.height = static_cast<int>(img->d_h);
        out.pts = pts;
        cb.ram(&out, cb.user);
        return UCODEC_OK;
    }

    DecConfig cfg_;
    vpx_codec_ctx_t decoder_{};
    std::string err_;
    /* an out-of-face picture is a permanent stream verdict (TD-31) */
    bool shape_unsupported_ = false;
    /* current packet's display base + frames it has displayed so far
     * (TD-14/P0-3b: pts + k, see decode()) */
    int64_t call_pts_ = 0;
    int call_out_ = 0;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_vpxvp9_encoder(const EncConfig& cfg,
                                                    std::string* reason,
                                                    ucodec_status* status) {
    auto enc = std::make_unique<VpxVp9Encoder>(cfg);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

std::unique_ptr<IDecoderImpl> create_vpxvp9_decoder(const DecConfig& cfg,
                                                    std::string* reason) {
    auto dec = std::make_unique<VpxVp9Decoder>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
