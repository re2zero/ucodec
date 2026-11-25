// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct x265 engine (E2, DESIGN-ENGINES.md section 5): the hevc SW
 * encoder bound to upstream x265. Fills the "x265" chain slot; the
 * libavcodec wrapper that used to back the ff-x265 comparison engine was
 * removed in 0.3.0.
 *
 * Mapping = the historical wrapper's effective shape (n6.1 libx265.c):
 * param default_preset from the codec row (ultrafast+zerolatency /
 * medium), ABR rc with kbps bitrate, vbvMaxBitrate 0 (rc_max_rate unset),
 * bRepeatHeaders = 1 (no GLOBAL_HEADER), keyint/bframes from the
 * session, I420 8-bit, frameNumThreads = UCODEC_ENC_THREADS or auto.
 * x265 NAL payloads are Annex-B and are delivered verbatim; pts rides
 * the picture's userData round-trip.
 *
 * P1-2 bitrate retarget: x265_encoder_reconfig accepts an ABR bitrate
 * change but in a no-VBV ABR session RateControl::reconfigureRC() never
 * updates the target (measured 2026-11-25: identical output at 200 kbps
 * and 4 Mbps), so the engine drains and reopens the encoder at the next
 * submission; that picture starts the new session as its IDR. */
#include "../encode/encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"

#include <x265.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ucodec {

namespace {

class X265Encoder final : public IEncoderImpl {
public:
    explicit X265Encoder(const EncConfig& cfg)
        : cfg_(cfg), bitrate_(cfg.bitrate) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "hevc") {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "x265 engine serves hevc only");
        }
        api_ = x265_api_get(0); /* 0 = default bit depth (8) */
        if (!api_) {
            return fail(reason, UCODEC_ERR_SW_FAILED, "x265_api_get failed");
        }
        params_ = api_->param_alloc();
        api_->param_default(params_);
        const char* preset = nullptr;
        const char* tune = nullptr;
        const char* const* o = cfg_.low_latency ? desc_->sw_ll_opts
                                                : desc_->sw_rec_opts;
        for (; o && *o; o += 2) {
            if (std::strcmp(o[0], "preset") == 0) preset = o[1];
            if (std::strcmp(o[0], "tune") == 0) tune = o[1];
        }
        if ((preset || tune) &&
            api_->param_default_preset(params_, preset, tune) < 0) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "param_default_preset failed");
        }
        /* Row-specific knobs (b-pyramid and friends) after the preset. */
        for (o = cfg_.low_latency ? desc_->sw_ll_opts : desc_->sw_rec_opts;
             o && *o; o += 2) {
            if (std::strcmp(o[0], "preset") == 0 ||
                std::strcmp(o[0], "tune") == 0)
                continue;
            if (api_->param_parse(params_, o[0], o[1]) < 0) {
                return fail(reason, UCODEC_ERR_SW_FAILED,
                            std::string("x265 option rejected: ") + o[0] +
                                "=" + o[1]);
            }
        }
        params_->rc.bitrate = static_cast<int>(kbps(cfg_.bitrate));
        params_->rc.rateControlMode = X265_RC_ABR;
        params_->rc.vbvMaxBitrate = 0; /* wrapper: rc_max_rate unset */
        params_->bRepeatHeaders = 1;   /* wrapper: no GLOBAL_HEADER */
        params_->sourceWidth = cfg_.width;
        params_->sourceHeight = cfg_.height;
        params_->fpsNum = cfg_.fps;
        params_->fpsDenom = 1;
        params_->frameNumThreads = env_threads();
        /* Wrapper parses keyint/bframes from the session (libx265.c):
         * gop_size/max_b_frames - the SW wrapper sets 0/3. CSP comes
         * from the pixel format (I420 8-bit). */
        {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d",
                     cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10);
            api_->param_parse(params_, "keyint", buf);
            snprintf(buf, sizeof(buf), "%d", cfg_.low_latency ? 0 : 3);
            api_->param_parse(params_, "bframes", buf);
        }
        params_->internalCsp = X265_CSP_I420;
        /* Wrapper VUI/GOP shape (libx265.c, unconditional fields):
         * video-signal-type present always, full range off for
         * YUV420P, open GOP (no CLOSED_GOP flag), PSNR off. The VUI
         * bits live in the SPS - without them the header mismatches. */
        params_->bEnablePsnr = 0;
        params_->bOpenGOP = 1;
        params_->vui.bEnableVideoSignalTypePresentFlag = 1;
        params_->vui.bEnableVideoFullRangeFlag = 0;
        /* X265_LOG_INFO = the x265 default: the log level is part of
         * the info-SEI option string, so it changes the bitstream. */
        params_->logLevel = X265_LOG_INFO;

        encoder_ = api_->encoder_open(params_);
        if (!encoder_) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "x265_encoder_open failed");
        }
        return UCODEC_OK;
    }

    ~X265Encoder() override {
        if (encoder_) api_->encoder_close(encoder_);
        if (params_) api_->param_free(params_);
    }

    bool accepts_format(int fmt) const override {
        return fmt == UCODEC_FMT_YUV420P; /* x265 8-bit I420 input */
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height) {
            err_ = "frame size does not match encoder config";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (!accepts_format(frame->format)) {
            err_ = "x265 engine does not accept input format";
            return UCODEC_ERR_INVALID_ARG;
        }
        if (cfg_.width < 64 || cfg_.height < 64) {
            err_ = "x265 requires width/height >= 64 (wrapper refusals)";
            return UCODEC_ERR_INVALID_ARG;
        }
        /* A failed bitrate restart leaves the session closed; retry the
         * open here so the session either recovers or reports honestly. */
        if (!encoder_) {
            encoder_ = api_->encoder_open(params_);
            if (!encoder_) {
                return fail(nullptr, UCODEC_ERR_SW_FAILED,
                            "x265_encoder_open retry failed");
            }
        }
        /* P1-2: an ABR retarget restarts the session (see the file
         * comment). Delayed pictures drain through the callback first,
         * then the new session's first picture is this frame (IDR). */
        if (pending_bitrate_ != 0) {
            /* A fresh session has nothing buffered: skip the flush (the
             * EOS path is only meaningful after a submission). */
            if (submitted_) {
                const ucodec_status fst = drain_delayed(cb, user);
                if (fst != UCODEC_OK) return fst;
            }
            api_->encoder_close(encoder_);
            encoder_ = nullptr;
            bitrate_ = pending_bitrate_;
            pending_bitrate_ = 0;
            params_->rc.bitrate = static_cast<int>(kbps(bitrate_));
            encoder_ = api_->encoder_open(params_);
            if (!encoder_) {
                return fail(nullptr, UCODEC_ERR_SW_FAILED,
                            "x265_encoder_open(bitrate restart) failed");
            }
            if (pending_keyframes_ != 0) --pending_keyframes_;
            submitted_ = false;
        }

        x265_picture pic_in{};
        api_->picture_init(params_, &pic_in);
        pic_in.planes[0] = frame->data[0];
        pic_in.planes[1] = frame->data[1];
        pic_in.planes[2] = frame->data[2];
        pic_in.stride[0] = frame->linesize[0];
        pic_in.stride[1] = frame->linesize[1];
        pic_in.stride[2] = frame->linesize[2];
        pic_in.bitDepth = 8;
        pic_in.pts = frame->pts; /* wrapper: x265pic.pts = pic->pts */
        pic_in.userData = reinterpret_cast<void*>(
            static_cast<intptr_t>(frame->pts));
        /* P1-1: picture_init() set X265_TYPE_AUTO; override it for one
         * queued request. The input field is the documented force point
         * (x265.h: "Must be specified on input pictures"). */
        const bool force_idr = pending_keyframes_ != 0;
        if (force_idr) pic_in.sliceType = X265_TYPE_IDR;

        x265_nal* nal = nullptr;
        uint32_t nnal = 0;
        x265_picture pic_out{};
        int frames_out = api_->encoder_encode(encoder_, &nal, &nnal, &pic_in,
                                              &pic_out);
        if (frames_out < 0) {
            err_ = "x265_encoder_encode failed";
            ULOG_DEBUG("x265-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        if (force_idr) --pending_keyframes_;
        submitted_ = true;
        if (nnal > 0) deliver(nal, nnal, pic_out, cb, user);
        return UCODEC_OK;
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        if (!submitted_) return UCODEC_OK;
        return drain_delayed(cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "x265"; }
    const std::string& last_error() const override { return err_; }

    ucodec_status request_keyframe() override {
        ++pending_keyframes_;
        return UCODEC_OK;
    }

    ucodec_status set_bitrate(int64_t bps) override {
        if (pending_bitrate_ == 0 && bps == bitrate_) return UCODEC_OK;
        if (bps == bitrate_) {
            pending_bitrate_ = 0; /* cancel a pending restart */
            return UCODEC_OK;
        }
        pending_bitrate_ = bps;
        return UCODEC_OK;
    }

private:
    static int64_t kbps(int64_t bps) {
        return bps / 1000 > 0 ? bps / 1000 : 1; /* x265 field is kbit/s */
    }

    ucodec_status drain_delayed(PacketCb cb, void* user) {
        /* Drain delayed frames (wrapper loop shape: until the encoder
         * reports none left). */
        while (true) {
            x265_nal* nal = nullptr;
            uint32_t nnal = 0;
            x265_picture pic_out{};
            int frames_out = api_->encoder_encode(encoder_, &nal, &nnal,
                                                  nullptr, &pic_out);
            if (frames_out < 0) {
                err_ = "x265_encoder_encode(flush) failed";
                return UCODEC_ERR_SW_FAILED;
            }
            if (nnal > 0) deliver(nal, nnal, pic_out, cb, user);
            if (frames_out == 0) break;
        }
        return UCODEC_OK;
    }

private:
    /* Wrapper's key detection (libx265.c is_keyframe): the output NAL
     * types, not the picture slice type. */
    static bool nal_is_keyframe(uint32_t type) {
        switch (type) {
            case NAL_UNIT_CODED_SLICE_BLA_W_LP:
            case NAL_UNIT_CODED_SLICE_BLA_W_RADL:
            case NAL_UNIT_CODED_SLICE_BLA_N_LP:
            case NAL_UNIT_CODED_SLICE_IDR_W_RADL:
            case NAL_UNIT_CODED_SLICE_IDR_N_LP:
            case NAL_UNIT_CODED_SLICE_CRA:
                return true;
            default:
                return false;
        }
    }

    void deliver(x265_nal* nal, uint32_t nnal, const x265_picture& pic_out,
                 PacketCb cb, void* user) {
        size_t total = 0;
        bool key = false;
        for (uint32_t i = 0; i < nnal; ++i) {
            total += nal[i].sizeBytes;
            if (nal_is_keyframe(nal[i].type)) key = true;
        }
        out_.resize(total);
        size_t off = 0;
        for (uint32_t i = 0; i < nnal; ++i) {
            std::memcpy(out_.data() + off, nal[i].payload, nal[i].sizeBytes);
            off += nal[i].sizeBytes;
        }
        /* pts/dts straight from the encoder output (wrapper shape:
         * pkt->pts = pic_out.pts, pkt->dts = pic_out.dts). */
        if (cb) cb(out_.data(), static_cast<int>(total), pic_out.pts,
                   pic_out.dts, key ? 1 : 0, user);
    }

    int env_threads() {
        /* Wrapper-effective resolution (E2 evidence): the generic
         * encoder layer resolves an unset thread count to 1 before the
         * libx265 wrapper sees it - frame-threads=1 in the SEI string.
         * UCODEC_ENC_THREADS honors explicit values (perf gate: 1). */
        if (const char* t = ::getenv("UCODEC_ENC_THREADS"))
            if (std::atoi(t) > 0) return std::atoi(t);
        return 1;
    }

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("x265-direct: %s", msg.c_str());
        return st;
    }

    EncConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    const x265_api* api_ = nullptr;
    x265_param* params_ = nullptr; /* param_alloc'd, param_free'd */
    x265_encoder* encoder_ = nullptr;
    bool submitted_ = false;         /* a picture reached the session */
    int64_t bitrate_ = 0;            /* target the open session carries */
    int64_t pending_bitrate_ = 0;    /* P1-2 restart queued for next submit */
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    std::vector<uint8_t> out_;
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_x265_encoder(const EncConfig& cfg,
                                                  std::string* reason) {
    auto enc = std::make_unique<X265Encoder>(cfg);
    if (enc->init(reason) != UCODEC_OK) return nullptr;
    return enc;
}

} // namespace ucodec
