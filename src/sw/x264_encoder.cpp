// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct x264 engine (E2, DESIGN-ENGINES.md section 5): the h264 SW
 * encoder bound to upstream x264. Fills the "x264" chain slot; the
 * libavcodec wrapper that used to back the ff-x264 comparison engine was
 * removed in 0.3.0.
 *
 * Mapping = the historical wrapper's effective shape (n6.1 libx264.c):
 * param default + preset/tune from the codec row (veryfast+zerolatency /
 * medium), ABR rc with kbps bitrate, vbv buffer = rc_buffer_size/1000
 * (kbits), keyint = session GOP, bframes 0/3, threads =
 * UCODEC_ENC_THREADS or auto, open GOP, fps 1/fps. b_annexb stays at
 * the x264 default (1) - the NAL payloads are already Annex-B and are
 * delivered verbatim, pts/dts straight from pic_out.
 *
 * P1-2 bitrate retarget: x264_encoder_reconfig does not change an ABR
 * bitrate (upstream reconfig only carries VBV/CBR and CRF; measured
 * 2026-11-25: it returns 0 and keeps the old target), so the engine
 * drains and reopens the encoder at the next submission; that picture
 * starts the new session as its IDR. */
#include "../encode/encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"

#include <x264.h>

#include <cstdlib>
#include <cstring>
#include <string>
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
        x264_param_default(&params_);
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
        if ((preset || tune) &&
            x264_param_default_preset(&params_, preset, tune) < 0) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "x264_param_default_preset failed");
        }
        params_.rc.i_bitrate = static_cast<int>(kbps(cfg_.bitrate));
        params_.rc.i_rc_method = X264_RC_ABR;
        /* No vbv: the SW wrapper never sets rc_buffer_size (that is a
         * VAAPI/NVENC session field) - x264 runs pure ABR here. */
        params_.i_width = cfg_.width;
        params_.i_height = cfg_.height;
        params_.i_keyint_max =
            cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10;
        params_.i_bframe = cfg_.low_latency ? 0 : 3;
        params_.i_threads = env_threads();
        /* Wrapper-effective shape (option string, E2 evidence): bf=0
         * sessions run open GOP, bf>0 sessions closed GOP. */
        params_.b_open_gop = cfg_.low_latency ? 1 : 0;
        params_.i_fps_num = cfg_.fps;
        params_.i_fps_den = 1;
        params_.i_log_level = X264_LOG_WARNING;
        /* P1-6: SDR colour description in the VUI. The linked x264
         * (build 160) has no HDR10 mastering/CLL fields - a description
         * asking for those groups is refused as a whole (nothing is
         * applied) instead of dropping them silently. */
        if (cfg_.has_color) {
            std::string why;
            if (!apply_color(cfg_.color, &why))
                return fail(reason, UCODEC_ERR_UNSUPPORTED, why);
        }
        /* The encoder opens lazily at the first frame: i_csp follows
         * the input format (I420/NV12), the wrapper's lazy shape. */
        return UCODEC_OK;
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
        if (!apply_color(info, &why)) {
            err_ = why;
            return UCODEC_ERR_UNSUPPORTED;
        }
        cfg_.has_color = true;
        cfg_.color = info;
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
            params_.rc.i_bitrate = static_cast<int>(kbps(bitrate_));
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
            params_.rc.i_bitrate = static_cast<int>(kbps(bps));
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
    bool apply_color(const ucodec_color_info& info, std::string* why) {
        if (info.mastering_display_present ||
            info.content_light_level_present) {
            *why = "linked x264 has no HDR10 mastering/CLL fields";
            return false;
        }
        params_.vui.b_fullrange = info.range;
        params_.vui.i_colorprim = info.primaries;
        params_.vui.i_transfer = info.transfer;
        params_.vui.i_colmatrix = info.matrix;
        return true;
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
