// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct libvpx VP8 engine (encoder + decoder). libvpx already backs the
 * "vpx-vp9" slot, so VP8 needs no new third-party library: the same
 * linked libvpx exposes vpx_codec_vp8_cx()/vpx_codec_vp8_dx() next to
 * the VP9 interfaces.
 *
 * VP8 is 8-bit 4:2:0 only and has no in-band colour description (the
 * container carries it), so 10-bit sessions and set_color_info requests
 * are refused as UNSUPPORTED. Packet contract is the elementary frame
 * (libvpx consumes/produces the raw VP8 frame a Matroska/WebM block
 * carries); like VP9, both packet-format modes pass through because
 * there is no MP4 NAL relay.
 *
 * The encoder reuses the VP9 adapter's shapes (timebase 1/fps, target
 * bitrate in kbit/s, kf_max_dist = GOP, realtime/good deadline, CBR for
 * low-latency, VP8E_SET_CPUUSED 8/4) minus the VP9-only profile and
 * colour controls. VP8 has no B-frames, so a positive bframes tuning is
 * refused.
 *
 * Display-time PTS follows the VP9 adapter's rule (TD-14/P0-3b): the
 * k-th picture displayed from one packet carries pts + k. VP8 has no
 * superframes and no reordering, so in practice one packet displays at
 * most one picture; the rule still covers invisible alt-ref packets
 * that display nothing. The decoder is kept single-threaded on purpose:
 * libvpx's VP8 frame-parallel mode would move pictures between decode
 * calls and break that per-call numbering. */
#include "../encode/encoder_impl.h"
#include "../decode/decoder_impl.h"

#include "../common/uc_log.h"
#include "sw_profile.h"

#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vpx_encoder.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace ucodec {

namespace {

std::string vpx_vp8_status_text(vpx_codec_ctx_t* ctx) {
    std::string text = vpx_codec_error(ctx) ? vpx_codec_error(ctx) : "unknown";
    const char* detail = vpx_codec_error_detail(ctx);
    if (detail && *detail) {
        text += ": ";
        text += detail;
    }
    return text;
}

/* Same thread resolution as the VP9 adapter: the wrapper's
 * UCODEC_ENC_THREADS override, else the online CPU count. */
int vpx_threads() {
    int n = 0;
    if (const char* t = ::getenv("UCODEC_ENC_THREADS")) n = ::atoi(t);
    if (n > 0) return n;
    long cpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    return cpus > 0 ? static_cast<int>(cpus) : 1;
}

} // namespace

/* ---------------- encoder ---------------- */

class VpxVp8Encoder final : public IEncoderImpl {
public:
    explicit VpxVp8Encoder(const EncConfig& cfg)
        : cfg_(cfg), bitrate_(cfg.bitrate) {}

    ucodec_status init(std::string* reason) {
        if (cfg_.codec != "vp8") {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "vpx engine serves vp8 only");
        }
        if (cfg_.bit_depth != 8) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "vp8 is 8-bit only");
        }
        if (cfg_.has_color) {
            /* VP8 has no in-band colour configuration; the container
             * carries it. Refuse instead of silently dropping it. */
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "vp8 carries no in-band colour description");
        }
        if (vpx_codec_enc_config_default(vpx_codec_vp8_cx(), &enccfg_, 0) !=
            VPX_CODEC_OK) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "vpx_codec_enc_config_default failed");
        }
        enccfg_.g_w = static_cast<unsigned int>(cfg_.width);
        enccfg_.g_h = static_cast<unsigned int>(cfg_.height);
        enccfg_.g_timebase.num = 1;
        enccfg_.g_timebase.den = static_cast<unsigned int>(cfg_.fps);
        enccfg_.g_threads = vpx_threads();
        apply_rate_control(&enccfg_);
        enccfg_.kf_max_dist = static_cast<unsigned int>(
            cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10);
        /* Low latency means one packet per submitted frame; recording
         * keeps libvpx's default lag for quality (same as VP9). */
        if (cfg_.low_latency) enccfg_.g_lag_in_frames = 0;
        deadline_ = cfg_.low_latency ? VPX_DL_REALTIME : VPX_DL_GOOD_QUALITY;
        cpu_used_ = cfg_.low_latency ? 8 : 4;

        if (vpx_codec_enc_init(&encoder_, vpx_codec_vp8_cx(), &enccfg_, 0) !=
            VPX_CODEC_OK) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        std::string("vpx_codec_enc_init: ") +
                            vpx_vp8_status_text(&encoder_));
        }
        vpx_codec_control(&encoder_, VP8E_SET_CPUUSED, cpu_used_);
        return UCODEC_OK;
    }

    ~VpxVp8Encoder() override { vpx_codec_destroy(&encoder_); }

    /* VP8 has no in-band colour description: the container carries the
     * Colour/Matroska element, so refuse the request as a whole (the
     * session stays usable, same as the H.264/HDR10 path). */
    ucodec_status set_color_info(const ucodec_color_info&) override {
        err_ = "vp8 carries no in-band colour description";
        return UCODEC_ERR_UNSUPPORTED;
    }

    bool accepts_format(int fmt) const override {
        return fmt == UCODEC_FMT_YUV420P; /* VP8 is I420 8-bit only */
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (!accepts_format(frame->format)) {
            err_ = "vp8 encoder accepts I420 (YUV420P) input only";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (!frame->data[1] || !frame->data[2]) {
            err_ = "vp8 input needs all three planes";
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
        img.stride[VPX_PLANE_Y] = static_cast<unsigned int>(frame->linesize[0]);
        img.stride[VPX_PLANE_U] = static_cast<unsigned int>(frame->linesize[1]);
        img.stride[VPX_PLANE_V] = static_cast<unsigned int>(frame->linesize[2]);
        /* VPX_EFLAG_FORCE_KF, not VP8_EFLAG_* (decoder flags). Consumed
         * only after libvpx accepted the picture. */
        const bool force_key = pending_keyframes_ != 0;
        const long flags = force_key ? VPX_EFLAG_FORCE_KF : 0;
        if (vpx_codec_encode(&encoder_, &img,
                             static_cast<int64_t>(frame->pts), 1, flags,
                             deadline_) != VPX_CODEC_OK) {
            err_ = std::string("vpx_codec_encode: ") +
                   vpx_vp8_status_text(&encoder_);
            ULOG_DEBUG("vpx-vp8: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        if (force_key) --pending_keyframes_;
        return drain(cb, user);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        /* libvpx's EOS drains in stages (the VP9 adapter measured a
         * recording tail needing several NULL encodes), so keep calling
         * until a call yields no packet. */
        for (int i = 0; i < 1000; ++i) {
            if (vpx_codec_encode(&encoder_, nullptr, 0, 1, 0, deadline_) !=
                VPX_CODEC_OK) {
                err_ = "vpx_codec_encode(EOF) failed";
                return UCODEC_ERR_SW_FAILED;
            }
            const uint64_t before = packets_delivered_;
            const ucodec_status st = drain(cb, user);
            if (st != UCODEC_OK) return st;
            if (packets_delivered_ == before) return UCODEC_OK;
        }
        err_ = "vpx EOS did not drain within 1000 calls";
        return UCODEC_ERR_SW_FAILED;
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "vpx-vp8"; }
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
            ULOG_WARN("vpx-vp8: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        bitrate_ = bps;
        return UCODEC_OK;
    }

    ucodec_status set_sw_tuning(const SwTuning& tuning) override {
        /* VP8 has no B-frames: "0" is vacuously true, a positive count is
         * a knob libvpx does not have. */
        if (tuning.bframes > 0) {
            err_ = "vp8 has no bframes knob (no B frames)";
            ULOG_INFO("vpx-vp8: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        int cpu = -1;
        if (!tuning.preset.empty() &&
            (!sw::parse_decimal(tuning.preset, &cpu) ||
             cpu > sw::kVpxMaxCpuUsed)) {
            err_ = "vp8 preset is cpu-used 0.." +
                   std::to_string(sw::kVpxMaxCpuUsed);
            ULOG_WARN("vpx-vp8: %s", err_.c_str());
            return UCODEC_ERR_INVALID_ARG;
        }
        vpx_codec_enc_cfg_t next = enccfg_;
        if (tuning.threads > 0) next.g_threads = tuning.threads;
        if (tuning.lookahead >= 0) next.g_lag_in_frames = tuning.lookahead;
        apply_rate_control(&next, tuning);
        const int next_cpu = cpu >= 0 ? cpu : cpu_used_;
        vpx_codec_ctx_t reopened{};
        const vpx_codec_err_t err =
            vpx_codec_enc_init(&reopened, vpx_codec_vp8_cx(), &next, 0);
        if (err != VPX_CODEC_OK) {
            const char* detail = vpx_codec_error_detail(&reopened);
            err_ = std::string("vpx tuning rejected by vpx_codec_enc_init: ") +
                   (detail && *detail ? detail
                                      : vpx_codec_err_to_string(err));
            vpx_codec_destroy(&reopened);
            ULOG_WARN("vpx-vp8: %s", err_.c_str());
            return UCODEC_ERR_INVALID_ARG;
        }
        vpx_codec_control(&reopened, VP8E_SET_CPUUSED, next_cpu);
        vpx_codec_destroy(&encoder_);
        encoder_ = reopened;
        enccfg_ = next;
        cpu_used_ = next_cpu;
        cfg_.sw_tuning = tuning;
        return UCODEC_OK;
    }

private:
    static int64_t kbps(int64_t bps) {
        return bps / 1000 > 0 ? bps / 1000 : 1; /* libvpx field is kbit/s */
    }

    int vbv_ms_for(const SwTuning& t) const {
        if (t.has && t.vbv_ms >= 0) return t.vbv_ms;
        return cfg_.low_latency ? sw::kLowLatencyVbvMs : 0;
    }

    /* Same rate-control shape as the VP9 adapter: native CBR with a
     * one-second buffer for low latency, VBR for recording (an explicit
     * vbv_ms bounds the swing there). */
    void apply_rate_control(vpx_codec_enc_cfg_t* cfg,
                            const SwTuning& tuning) const {
        cfg->rc_target_bitrate =
            static_cast<unsigned int>(kbps(bitrate_)); /* kbps */
        const int ms = vbv_ms_for(tuning);
        cfg->rc_end_usage = cfg_.low_latency ? VPX_CBR : VPX_VBR;
        if (ms > 0) {
            cfg->rc_buf_sz = static_cast<unsigned int>(ms);
            cfg->rc_buf_initial_sz =
                static_cast<unsigned int>(std::max(1, ms / 2));
            cfg->rc_buf_optimal_sz =
                static_cast<unsigned int>(std::max(1, ms * 6 / 10));
        }
    }
    void apply_rate_control(vpx_codec_enc_cfg_t* cfg) const {
        apply_rate_control(cfg, cfg_.sw_tuning);
    }

    ucodec_status drain(PacketCb cb, void* user) {
        vpx_codec_iter_t iter = nullptr;
        while (const vpx_codec_cx_pkt_t* pkt =
                   vpx_codec_get_cx_data(&encoder_, &iter)) {
            if (pkt->kind != VPX_CODEC_CX_FRAME_PKT) continue;
            if (!pkt->data.frame.sz) continue;
            const int64_t pts = static_cast<int64_t>(pkt->data.frame.pts);
            const bool key = (pkt->data.frame.flags & VPX_FRAME_IS_KEY) != 0;
            ++packets_delivered_;
            if (cb)
                cb(static_cast<const uint8_t*>(pkt->data.frame.buf),
                   static_cast<int>(pkt->data.frame.sz), pts, pts,
                   key ? 1 : 0, user);
        }
        return UCODEC_OK;
    }

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& why) {
        err_ = why;
        if (reason) *reason = why;
        return st;
    }

    EncConfig cfg_;
    vpx_codec_ctx_t encoder_{};
    vpx_codec_enc_cfg_t enccfg_{};
    unsigned long deadline_ = 0; /* VPX_DL_* */
    int cpu_used_ = 4;
    int64_t bitrate_ = 0;            /* target the live config carries */
    uint32_t pending_keyframes_ = 0; /* forced-key queue */
    uint64_t packets_delivered_ = 0; /* flush loop: did EOS emit? */
    std::string err_;
};

/* ---------------- decoder ---------------- */

class VpxVp8Decoder final : public IDecoderImpl {
public:
    explicit VpxVp8Decoder(const DecConfig& cfg) : cfg_(cfg) {}

    ucodec_status init(std::string* reason) {
        if (cfg_.codec != "vp8") {
            err_ = "vpx engine serves vp8 only";
            if (reason) *reason = err_;
            return UCODEC_ERR_UNSUPPORTED;
        }
        vpx_codec_dec_cfg_t deccfg{};
        /* Deterministic per-call output order, see the file comment. */
        deccfg.threads = 1;
        if (vpx_codec_dec_init(&decoder_, vpx_codec_vp8_dx(), &deccfg, 0) !=
            VPX_CODEC_OK) {
            err_ = "vpx_codec_dec_init failed";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        return UCODEC_OK;
    }

    ~VpxVp8Decoder() override { vpx_codec_destroy(&decoder_); }

    /* The single-thread contract above is intentional: no thread knob. */
    bool supports_threads() const override { return false; }

    ucodec_status decode(const uint8_t* data, int size, int64_t pts,
                         const FrameCb& cb) override {
        if (!data || size <= 0) return UCODEC_ERR_INVALID_ARG;
        if (!cb.ram) return UCODEC_OK;
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        call_pts_ = pts;
        call_out_ = 0;
        return feed_and_drain(data, static_cast<unsigned int>(size), cb);
    }

    ucodec_status flush(const FrameCb& cb) override {
        if (!cb.ram) return UCODEC_OK;
        if (shape_unsupported_) return UCODEC_ERR_UNSUPPORTED;
        /* NULL decode = EOS marker; there is nothing held for VP8. */
        return feed_and_drain(nullptr, 0, cb);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "vpx-vp8"; }
    const std::string& last_error() const override { return err_; }

private:
    ucodec_status feed_and_drain(const uint8_t* data, unsigned int size,
                                 const FrameCb& cb) {
        if (vpx_codec_decode(&decoder_, data, size, nullptr, 0) !=
            VPX_CODEC_OK) {
            err_ = std::string("vpx_codec_decode: ") +
                   vpx_vp8_status_text(&decoder_);
            ULOG_DEBUG("vpx-vp8: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        vpx_codec_iter_t iter = nullptr;
        while (const vpx_image_t* img = vpx_codec_get_frame(&decoder_, &iter)) {
            const ucodec_status st = deliver(img, call_pts_ + call_out_++, cb);
            if (st != UCODEC_OK) return st;
        }
        return UCODEC_OK;
    }

    ucodec_status deliver(const vpx_image_t* img, int64_t pts,
                          const FrameCb& cb) {
        /* VP8 is 8-bit 4:2:0 only. A stream outside that face is a
         * permanent shape verdict, not a silently dropped picture
         * (TD-31, same policy as the VP9 adapter). */
        if (img->fmt != VPX_IMG_FMT_I420) {
            shape_unsupported_ = true;
            err_ = "vpx-vp8: I420 8-bit output only (stream shape outside "
                   "the direct decode contract)";
            ULOG_WARN("%s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        ucodec_frame out{};
        out.data[0] = img->planes[VPX_PLANE_Y];
        out.linesize[0] = static_cast<int>(img->stride[VPX_PLANE_Y]);
        out.data[1] = img->planes[VPX_PLANE_U];
        out.linesize[1] = static_cast<int>(img->stride[VPX_PLANE_U]);
        out.data[2] = img->planes[VPX_PLANE_V];
        out.linesize[2] = static_cast<int>(img->stride[VPX_PLANE_V]);
        out.format = UCODEC_FMT_YUV420P;
        out.width = static_cast<int>(img->d_w);
        out.height = static_cast<int>(img->d_h);
        out.pts = pts;
        cb.ram(&out, cb.user);
        return UCODEC_OK;
    }

    DecConfig cfg_;
    vpx_codec_ctx_t decoder_{};
    std::string err_;
    bool shape_unsupported_ = false;
    int64_t call_pts_ = 0;
    int call_out_ = 0;
};

std::unique_ptr<IEncoderImpl> create_vpxvp8_encoder(const EncConfig& cfg,
                                                    std::string* reason,
                                                    ucodec_status* status) {
    auto enc = std::make_unique<VpxVp8Encoder>(cfg);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

std::unique_ptr<IDecoderImpl> create_vpxvp8_decoder(const DecConfig& cfg,
                                                    std::string* reason) {
    auto dec = std::make_unique<VpxVp8Decoder>(cfg);
    if (dec->init(reason) != UCODEC_OK) return nullptr;
    return dec;
}

} // namespace ucodec
