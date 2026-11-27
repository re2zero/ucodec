// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct x264 engine (E2, DESIGN-ENGINES.md section 5): the h264 SW
 * encoder bound to upstream x264. Fills the "x264" chain slot; the
 * libavcodec wrapper that used to back the ff-x264 comparison engine was
 * removed in 0.3.0.
 *
 * Mapping = the historical wrapper's effective shape (n6.1 libx264.c):
 * param default + preset/tune from the codec row (low latency:
 * veryfast+zerolatency; recording: veryfast with the bounded profile
 * below), ABR rc with kbps bitrate, keyint = session GOP, bframes 0/3,
 * open GOP, fps 1/fps. b_annexb stays at the x264 default (1) - the NAL
 * payloads are already Annex-B and are delivered verbatim, pts/dts
 * straight from pic_out.
 *
 * P1-7 recording profile: upstream's recording shape (medium, 40-frame
 * rc-lookahead, auto threads) is an offline encode shape - at 4K it
 * plateaued at ~2.96 GB RSS (40 lookahead frames + 24 frame threads on
 * a 16-core machine). Recording sessions now hold the lookahead at
 * sw::kRecordingLookahead and cap frame threads by the frame-pool
 * budget in sw_profile.h; UCODEC_ENC_THREADS keeps its override role
 * and ucodec_encoder_set_sw_tuning() overrides preset/threads/lookahead/
 * bframes per session.
 *
 * P1-2 bitrate retarget: x264_encoder_reconfig does not change an ABR
 * bitrate (upstream reconfig only carries VBV/CBR and CRF; measured
 * 2026-11-25: it returns 0 and keeps the old target), so the engine
 * drains and reopens the encoder at the next submission; that picture
 * starts the new session as its IDR.
 *
 * P1-8 rate control: low-latency sessions are constant bitrate. x264
 * has no X264_RC_CBR in its public API (the enum is CQP/CRF/ABR), its
 * CBR shape is ABR with a VBV whose peak rate equals the target, so
 * that is what the low-latency profile sets (one-second buffer).
 * Recording sessions keep plain ABR; ucodec_sw_tuning.vbv_ms adds a
 * VBV there to bound the swing without pinning the bitrate. The buffer
 * never reorders pictures (bf=0 on low latency), so dts == pts is
 * unchanged. */
#include "../encode/encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"
#include "sw_profile.h"

#include <x264.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace ucodec {

namespace {

class X264Encoder final : public IEncoderImpl {
public:
    explicit X264Encoder(const EncConfig& cfg)
        : cfg_(cfg), bitrate_(cfg.bitrate) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "h264") {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "x264 engine serves h264 only");
        }
        if (cfg_.bit_depth != 8) {
            /* P1-5: H.264 10-bit is outside the public contract (10-bit
             * encode is HEVC/AV1 only); refuse the depth instead of
             * encoding the frame as 8-bit. */
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "x264 engine encodes 8-bit h264 only");
        }
        if (!build_params(reason))
            return UCODEC_ERR_SW_FAILED;
        /* The encoder opens lazily at the first frame: i_csp follows
         * the input format (I420/NV12), the wrapper's lazy shape. */
        return UCODEC_OK;
    }

    /* P1-7: (re)build params_ from the session config and the accepted
     * tuning. Returns false when the requested preset is unknown (the
     * tuning setter maps that to INVALID_ARG; init only ever sees the
     * codec table's own preset, so a failure there is a table bug). */
    bool build_params(std::string* reason) {
        x264_param_t p;
        x264_param_default(&p);
        /* Row options: {preset, value, tune, value, nullptr} - the same
         * strings the wrapper feeds through av_opt. */
        const char* preset = nullptr;
        const char* tune = nullptr;
        const char* const* o = cfg_.low_latency ? desc_->sw_ll_opts
                                                : desc_->sw_rec_opts;
        for (; o && *o; o += 2) {
            if (std::strcmp(o[0], "preset") == 0) preset = o[1];
            if (std::strcmp(o[0], "tune") == 0) tune = o[1];
        }
        /* P1-7: an explicit tuning preset replaces the profile preset. */
        if (cfg_.sw_tuning.has && !cfg_.sw_tuning.preset.empty())
            preset = cfg_.sw_tuning.preset.c_str();
        if ((preset || tune) &&
            x264_param_default_preset(&p, preset, tune) < 0) {
            err_ = std::string("x264 preset rejected: ")
                    + (preset ? preset : tune);
            if (reason) *reason = err_;
            return false;
        }
        apply_rate_control(&p);
        p.i_width = cfg_.width;
        p.i_height = cfg_.height;
        p.i_keyint_max = cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10;
        p.i_bframe = cfg_.low_latency ? 0 : 3;
        if (cfg_.sw_tuning.has && cfg_.sw_tuning.bframes >= 0)
            p.i_bframe = cfg_.sw_tuning.bframes;
        /* Wrapper-effective shape (option string, E2 evidence): bf=0
         * sessions run open GOP, bf>0 sessions closed GOP. */
        p.b_open_gop = p.i_bframe == 0 ? 1 : 0;
        p.i_fps_num = cfg_.fps;
        p.i_fps_den = 1;
        p.i_log_level = X264_LOG_WARNING;
        apply_tuning_shape(&p);
        /* P1-6: SDR colour description in the VUI. The linked x264
         * (build 160) has no HDR10 mastering/CLL fields - a description
         * asking for those groups is refused as a whole (nothing is
         * applied) instead of dropping them silently. */
        if (cfg_.has_color) {
            std::string why;
            if (!apply_color(&p, cfg_.color, &why)) {
                err_ = why;
                return false;
            }
        }
        params_ = p;
        return true;
    }

    /* P1-7: thread/lookahead shape. The recording profile is bounded by
     * default (see sw_profile.h): a 4K x264 `medium` session otherwise
     * holds a 40-frame lookahead plus auto threads and plateaus at
     * ~2.96 GB. UCODEC_ENC_THREADS keeps its historic override
     * semantics (<=0 => x264 auto); an explicit tuning wins over it. A
     * tuning thread count is an upper bound: x264 clips it at its own
     * ceiling instead of refusing (apply_tuning_threads). */
    void apply_tuning_shape(x264_param_t* p) {
        const bool has = cfg_.sw_tuning.has;
        if (cfg_.low_latency) {
            /* tune=zerolatency already disabled the lookahead and
             * B-frames; the public layer refuses tuning that asks for
             * buffering in a low-latency session. Frame threads stay
             * latency-free here: zerolatency selects sliced threads. */
            p->i_threads = env_threads();
            if (has && cfg_.sw_tuning.threads > 0)
                p->i_threads = tuning_threads();
            return;
        }
        p->rc.i_lookahead = (has && cfg_.sw_tuning.lookahead >= 0)
                                    ? cfg_.sw_tuning.lookahead
                                    : sw::kRecordingLookahead;
        if (has && cfg_.sw_tuning.threads > 0) {
            p->i_threads = tuning_threads();
        } else if (const char* t = ::getenv("UCODEC_ENC_THREADS")) {
            p->i_threads = std::atoi(t); /* <=0 -> x264 auto */
        } else {
            p->i_threads = sw::recording_frame_threads(
                cfg_.width, cfg_.height, auto_frame_threads());
        }
    }

    /* The session's explicit thread budget, capped at x264's own
     * ceiling (its internal X264_THREAD_MAX = 128; x264 would clip
     * silently at open, so the cap is applied here where it is
     * visible). Only called with a positive tuning.threads. */
    int tuning_threads() const {
        return std::min(cfg_.sw_tuning.threads, sw::kX264MaxFrameThreads);
    }

    /* P1-8: the VBV buffer duration this session carries. Low latency
     * is CBR-shaped with a one-second buffer; recording has no VBV
     * unless the caller asks for one. */
    int vbv_ms() const {
        if (cfg_.sw_tuning.has && cfg_.sw_tuning.vbv_ms >= 0)
            return cfg_.sw_tuning.vbv_ms;
        return cfg_.low_latency ? sw::kLowLatencyVbvMs : 0;
    }

    /* P1-8: rate-control fields derived from the live target. x264 has
     * no X264_RC_CBR - its CBR shape is ABR with the VBV peak rate
     * equal to the target (the CLI's --bitrate X --vbv-maxrate X
     * --vbv-bufsize X), which is what the low-latency profile sets.
     * The buffer is duration-based so a P1-2 retarget keeps the same
     * one-second model at the new bitrate. */
    void apply_rate_control(x264_param_t* p) const {
        const int target = static_cast<int>(kbps(bitrate_));
        p->rc.i_bitrate = target;
        p->rc.i_rc_method = X264_RC_ABR;
        const int ms = vbv_ms();
        if (ms > 0) {
            p->rc.i_vbv_max_bitrate = target;
            p->rc.i_vbv_buffer_size = sw::vbv_kbits(bitrate_, ms);
            p->rc.f_vbv_buffer_init = 0.9f; /* x264 default */
        } else {
            /* No VBV: pure ABR (the historical recording shape). */
            p->rc.i_vbv_max_bitrate = 0;
            p->rc.i_vbv_buffer_size = 0;
        }
    }

    ~X264Encoder() override {
        if (encoder_) x264_encoder_close(encoder_);
    }

    /* P1-6: applied before the lazy open; the public layer guarantees no
     * picture was submitted, so the VUI can still be (re)written. */
    ucodec_status set_color_info(const ucodec_color_info& info) override {
        if (opened_) {
            err_ = "x264 session already opened";
            return UCODEC_ERR_INVALID_ARG;
        }
        std::string why;
        if (!apply_color(&params_, info, &why)) {
            err_ = why;
            return UCODEC_ERR_UNSUPPORTED;
        }
        cfg_.has_color = true;
        cfg_.color = info;
        return UCODEC_OK;
    }

    /* P1-7: rebuild the (not yet opened) x264 configuration with the
     * requested shape. The public layer guarantees nothing was coded,
     * so the configuration may still change; a queued keyframe request
     * and a pending bitrate target live in this object and survive. */
    ucodec_status set_sw_tuning(const SwTuning& tuning) override {
        /* x264 opens lazily at the first submission. An open-but-unused
         * session is reachable when the first encode failed before
         * coding; closing it is lossless because no picture was
         * delivered. */
        if (opened_) {
            x264_encoder_close(encoder_);
            encoder_ = nullptr;
            opened_ = false;
        }
        const SwTuning previous = cfg_.sw_tuning;
        cfg_.sw_tuning = tuning;
        std::string why;
        if (!build_params(&why)) {
            cfg_.sw_tuning = previous;
            err_ = why;
            return UCODEC_ERR_INVALID_ARG;
        }
        return UCODEC_OK;
    }

    bool accepts_format(int fmt) const override {
        return fmt == UCODEC_FMT_YUV420P || fmt == UCODEC_FMT_NV12;
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (!accepts_format(frame->format)) {
            err_ = "x264 engine does not accept input format";
            return UCODEC_ERR_INVALID_ARG;
        }
        /* P1-2: x264 0.160 cannot retarget an ABR bitrate in-session
         * (x264_encoder_reconfig returns 0 but keeps the internal
         * bitrate; upstream only applies VBV/CBR + CRF there, measured
         * 2026-11-25). Restart instead: drain the old encoder through
         * the callback, reopen with the new target. The first picture of
         * a fresh x264 session is an IDR, so the stream stays joinable;
         * a queued keyframe request is satisfied by that picture. */
        if (pending_bitrate_ != 0) {
            const ucodec_status fst = drain_delayed(cb, user);
            if (fst != UCODEC_OK) return fst;
            x264_encoder_close(encoder_);
            encoder_ = nullptr;
            opened_ = false;
            bitrate_ = pending_bitrate_;
            pending_bitrate_ = 0;
            /* The VBV peak rate and buffer follow the new target (the
             * buffer's one-second model is bitrate-relative). */
            apply_rate_control(&params_);
            if (pending_keyframes_ != 0) --pending_keyframes_;
        }
        if (!opened_) {
            params_.i_csp = frame->format == UCODEC_FMT_NV12
                                ? X264_CSP_NV12
                                : X264_CSP_I420;
            encoder_ = x264_encoder_open(&params_);
            if (!encoder_) {
                return fail(nullptr, UCODEC_ERR_SW_FAILED,
                            "x264_encoder_open failed");
            }
            opened_ = true;
        }

        x264_picture_t pic{};
        pic.img.i_csp = frame->format == UCODEC_FMT_NV12 ? X264_CSP_NV12
                                                         : X264_CSP_I420;
        pic.img.i_plane =
            frame->format == UCODEC_FMT_NV12 ? 2 : 3;
        for (int i = 0; i < pic.img.i_plane; ++i) {
            pic.img.plane[i] = frame->data[i];
            pic.img.i_stride[i] = frame->linesize[i];
        }
        pic.i_pts = frame->pts;
        /* P1-1: a queued request makes this picture an IDR. x264's
         * forced-type contract (x264.h IS_X264_TYPE_I): i_type alone,
         * no qp override. Consumed only after x264 accepted it. */
        const bool force_idr = pending_keyframes_ != 0;
        if (force_idr) pic.i_type = X264_TYPE_IDR;

        x264_nal_t* nal = nullptr;
        int nnal = 0;
        x264_picture_t pic_out{};
        if (x264_encoder_encode(encoder_, &nal, &nnal, &pic, &pic_out) < 0) {
            err_ = "x264_encoder_encode failed";
            ULOG_DEBUG("x264-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        if (force_idr) --pending_keyframes_;
        /* b_annexb stays 1: NAL payloads carry Annex-B start codes and
         * are delivered verbatim (wrapper's encode_nals shape). */
        if (nnal > 0) {
            size_t total = 0;
            for (int i = 0; i < nnal; ++i) total += nal[i].i_payload;
            out_.resize(total);
            size_t off = 0;
            for (int i = 0; i < nnal; ++i) {
                std::memcpy(out_.data() + off, nal[i].p_payload,
                            nal[i].i_payload);
                off += static_cast<size_t>(nal[i].i_payload);
            }
            if (cb)
                cb(out_.data(), static_cast<int>(total), pic_out.i_pts,
                   pic_out.i_dts, pic_out.b_keyframe ? 1 : 0, user);
        }
        return UCODEC_OK;
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        return drain_delayed(cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "x264"; }
    const std::string& last_error() const override { return err_; }

    ucodec_status request_keyframe() override {
        ++pending_keyframes_;
        return UCODEC_OK;
    }

    ucodec_status set_bitrate(int64_t bps) override {
        if (pending_bitrate_ == 0 && bps == bitrate_) return UCODEC_OK;
        if (!opened_) {
            /* Lazy-open session: the target is written before open. */
            bitrate_ = bps;
            pending_bitrate_ = 0;
            apply_rate_control(&params_);
            return UCODEC_OK;
        }
        if (bps == bitrate_) {
            pending_bitrate_ = 0; /* cancel a pending restart */
            return UCODEC_OK;
        }
        pending_bitrate_ = bps;
        return UCODEC_OK;
    }

private:
    static int64_t kbps(int64_t bps) {
        return bps / 1000 > 0 ? bps / 1000 : 1; /* x264 field is kbit/s */
    }

    /* x264 VUI colour fields are raw H.273 code points; x264 writes
     * colour_description_present when any of the three is nonzero. */
    bool apply_color(x264_param_t* p, const ucodec_color_info& info,
                     std::string* why) {
        if (info.mastering_display_present ||
            info.content_light_level_present) {
            *why = "linked x264 has no HDR10 mastering/CLL fields";
            return false;
        }
        p->vui.b_fullrange = info.range;
        p->vui.i_colorprim = info.primaries;
        p->vui.i_transfer = info.transfer;
        p->vui.i_colmatrix = info.matrix;
        return true;
    }

    /* x264's automatic frame-thread count (encoder.c: cores * 1.5, capped
     * at 128); used as the upper bound for the recording pool cap. */
    static int auto_frame_threads() {
        unsigned cores = std::thread::hardware_concurrency();
        if (cores == 0) cores = 1;
        const int threads = static_cast<int>(cores * 3 / 2);
        return threads > 128 ? 128 : threads;
    }

    ucodec_status drain_delayed(PacketCb cb, void* user) {
        if (!opened_) return UCODEC_OK;
        /* Drain delayed frames (wrapper's flush loop shape: keep
         * calling until the encoder reports none delayed - lookahead
         * buffers hold frames with no NALs on the first flush calls). */
        do {
            x264_nal_t* nal = nullptr;
            int nnal = 0;
            x264_picture_t pic_out{};
            if (x264_encoder_encode(encoder_, &nal, &nnal, nullptr,
                                    &pic_out) < 0) {
                err_ = "x264_encoder_encode(flush) failed";
                return UCODEC_ERR_SW_FAILED;
            }
            if (nnal > 0) {
                size_t total = 0;
                for (int i = 0; i < nnal; ++i) total += nal[i].i_payload;
                out_.resize(total);
                size_t off = 0;
                for (int i = 0; i < nnal; ++i) {
                    std::memcpy(out_.data() + off, nal[i].p_payload,
                                nal[i].i_payload);
                    off += static_cast<size_t>(nal[i].i_payload);
                }
                if (cb)
                    cb(out_.data(), static_cast<int>(total), pic_out.i_pts,
                       pic_out.i_dts, pic_out.b_keyframe ? 1 : 0, user);
            }
        } while (x264_encoder_delayed_frames(encoder_) > 0);
        return UCODEC_OK;
    }

private:
    int env_threads() {
        if (const char* t = ::getenv("UCODEC_ENC_THREADS"))
            return std::atoi(t); /* <=0 -> x264 auto, wrapper shape */
        return 0;
    }

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("x264-direct: %s", msg.c_str());
        return st;
    }

    EncConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    x264_param_t params_{};
    x264_t* encoder_ = nullptr;
    bool opened_ = false;
    int64_t bitrate_ = 0;            /* target the open session carries */
    int64_t pending_bitrate_ = 0;    /* P1-2 restart queued for next submit */
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    std::vector<uint8_t> out_;
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_x264_encoder(const EncConfig& cfg,
                                                  std::string* reason,
                                                  ucodec_status* status) {
    auto enc = std::make_unique<X264Encoder>(cfg);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

} // namespace ucodec
