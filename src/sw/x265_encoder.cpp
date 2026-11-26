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
 * session, I420 8/10-bit, frameNumThreads = UCODEC_ENC_THREADS or auto.
 * x265 NAL payloads are Annex-B and are delivered verbatim; pts rides
 * the picture's userData round-trip.
 *
 * P1-5a 10-bit (cfg.bit_depth == 10): the multilib API object comes from
 * x265_api_get(10) (Debian builds 8/10/12-bit into one library), the
 * internal depth is 10 and input samples are 16-bit little-endian with
 * the 10 significant bits in the LOW bits. UCODEC_FMT_YUV420P10 passes
 * through (planar 16-bit); UCODEC_FMT_P010 is converted (>> 6, UV
 * de-interleaved) into a planar staging buffer. A linked libx265 without
 * a 10-bit API refuses the depth with UCODEC_ERR_UNSUPPORTED.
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
        const int depth = cfg_.bit_depth;
        if (depth != 8 && depth != 10) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "x265 engine serves 8/10-bit hevc only");
        }
        /* Multilib x265: the API object selects the compiled internal
         * bit depth (Debian libx265 builds 8/10/12-bit into one
         * library). A build without 10-bit refuses the depth honestly. */
        api_ = x265_api_get(depth);
        if (!api_) {
            if (depth == 10)
                return fail(reason, UCODEC_ERR_UNSUPPORTED,
                            "linked libx265 has no 10-bit API");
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
        params_->internalBitDepth = depth; /* 8 or 10 (multilib) */
        /* Wrapper VUI/GOP shape (libx265.c, unconditional fields):
         * video-signal-type present always, full range off for
         * YUV420P, open GOP (no CLOSED_GOP flag), PSNR off. The VUI
         * bits live in the SPS - without them the header mismatches. */
        params_->bEnablePsnr = 0;
        params_->bOpenGOP = 1;
        params_->vui.bEnableVideoSignalTypePresentFlag = 1;
        params_->vui.bEnableVideoFullRangeFlag = 0;
        /* P1-6: the requested colour description replaces the wrapper's
         * fixed VUI arm (video signal type stays present, full range and
         * the colour triple follow the caller; HDR10 groups ride the
         * MDCV/CLL strings/fields x265 emits as prefix SEI). */
        if (cfg_.has_color) apply_color(cfg_.color);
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

    ucodec_status set_color_info(const ucodec_color_info& info) override {
        if (submitted_) {
            err_ = "x265 session already coded pictures";
            return UCODEC_ERR_INVALID_ARG;
        }
        cfg_.has_color = true;
        cfg_.color = info;
        apply_color(info);
        /* The VUI is baked into the SPS at open; no picture exists yet,
         * so reopening is lossless. Queued keyframe requests and a
         * pending bitrate retarget live in this object and survive. */
        if (encoder_) {
            api_->encoder_close(encoder_);
            encoder_ = nullptr;
        }
        encoder_ = api_->encoder_open(params_);
        if (!encoder_)
            return fail(nullptr, UCODEC_ERR_SW_FAILED,
                        "x265_encoder_open(color reopen) failed");
        return UCODEC_OK;
    }

    ~X265Encoder() override {
        if (encoder_) api_->encoder_close(encoder_);
        if (params_) api_->param_free(params_);
    }

    bool accepts_format(int fmt) const override {
        if (cfg_.bit_depth == 10)
            return fmt == UCODEC_FMT_YUV420P10 || fmt == UCODEC_FMT_P010;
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
        uint8_t* planes[3] = {frame->data[0], frame->data[1], frame->data[2]};
        int strides[3] = {frame->linesize[0], frame->linesize[1],
                          frame->linesize[2]};
        if (cfg_.bit_depth == 10) {
            if (!frame->data[1] ||
                (frame->format == UCODEC_FMT_YUV420P10 && !frame->data[2])) {
                err_ = "10-bit x265 input needs all planes";
                return UCODEC_ERR_INVALID_ARG;
            }
            /* Chroma is half-size in both 10-bit faces; odd dimensions
             * have no defined 4:2:0 10-bit layout here. */
            if ((cfg_.width & 1) || (cfg_.height & 1)) {
                err_ = "10-bit x265 requires even width/height";
                return UCODEC_ERR_INVALID_ARG;
            }
            if (frame->format == UCODEC_FMT_P010)
                stage_p010(frame, planes, strides);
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
        pic_in.planes[0] = planes[0];
        pic_in.planes[1] = planes[1];
        pic_in.planes[2] = planes[2];
        pic_in.stride[0] = strides[0];
        pic_in.stride[1] = strides[1];
        pic_in.stride[2] = strides[2];
        pic_in.bitDepth = cfg_.bit_depth;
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

    /* P1-6: raw H.273/SEI values in, x265 VUI + HDR10 SEI fields out.
     * masteringDisplayColorVolume keeps the SEI's own units (0.00002 for
     * the chromaticity coordinates, 0.0001 cd/m^2 for the luminances);
     * maxCLL/maxFall are cd/m^2. The string must outlive encoder_open,
     * which is why it lives in a member. */
    void apply_color(const ucodec_color_info& info) {
        params_->vui.bEnableVideoSignalTypePresentFlag = 1;
        params_->vui.bEnableVideoFullRangeFlag = info.range;
        params_->vui.bEnableColorDescriptionPresentFlag = 1;
        params_->vui.colorPrimaries = info.primaries;
        params_->vui.transferCharacteristics = info.transfer;
        params_->vui.matrixCoeffs = info.matrix;
        if (info.mastering_display_present) {
            char buf[192];
            std::snprintf(
                buf, sizeof(buf), "G(%d,%d)B(%d,%d)R(%d,%d)WP(%d,%d)L(%d,%d)",
                info.display_primaries_x[0], info.display_primaries_y[0],
                info.display_primaries_x[1], info.display_primaries_y[1],
                info.display_primaries_x[2], info.display_primaries_y[2],
                info.white_point_x, info.white_point_y, info.max_luminance,
                info.min_luminance);
            mdcv_ = buf;
            params_->masteringDisplayColorVolume = mdcv_.c_str();
        } else {
            mdcv_.clear();
            params_->masteringDisplayColorVolume = nullptr;
        }
        if (info.content_light_level_present) {
            params_->maxCLL =
                static_cast<uint16_t>(info.max_content_light_level);
            params_->maxFALL =
                static_cast<uint16_t>(info.max_pic_average_light_level);
        } else {
            params_->maxCLL = 0;
            params_->maxFALL = 0;
        }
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
    /* P010 (10 bits in the HIGH bits, UV interleaved) -> planar 16-bit
     * samples with the 10 significant bits in the LOW bits, which is
     * what x265's 10-bit input expects (same layout as
     * UCODEC_FMT_YUV420P10, so that face passes through uncopied). */
    void stage_p010(const ucodec_frame* frame, uint8_t* planes[3],
                    int strides[3]) {
        const int w = cfg_.width;
        const int h = cfg_.height;
        const size_t y_bytes = static_cast<size_t>(w) * h * 2;
        const size_t c_bytes = static_cast<size_t>(w / 2) * (h / 2) * 2;
        p010_.resize(y_bytes + 2 * c_bytes);
        uint8_t* y = p010_.data();
        uint8_t* u = y + y_bytes;
        uint8_t* v = u + c_bytes;
        for (int row = 0; row < h; ++row) {
            const uint8_t* src =
                frame->data[0] + static_cast<size_t>(row) * frame->linesize[0];
            uint8_t* dst = y + static_cast<size_t>(row) * w * 2;
            for (int x = 0; x < w; ++x) {
                uint16_t s = 0;
                std::memcpy(&s, src + 2 * x, sizeof(s));
                s = static_cast<uint16_t>(s >> 6);
                std::memcpy(dst + 2 * x, &s, sizeof(s));
            }
        }
        for (int row = 0; row < h / 2; ++row) {
            const uint8_t* src =
                frame->data[1] + static_cast<size_t>(row) * frame->linesize[1];
            uint8_t* du = u + static_cast<size_t>(row) * (w / 2) * 2;
            uint8_t* dv = v + static_cast<size_t>(row) * (w / 2) * 2;
            for (int x = 0; x < w / 2; ++x) {
                uint16_t su = 0, sv = 0;
                std::memcpy(&su, src + 4 * x, sizeof(su));
                std::memcpy(&sv, src + 4 * x + 2, sizeof(sv));
                su = static_cast<uint16_t>(su >> 6);
                sv = static_cast<uint16_t>(sv >> 6);
                std::memcpy(du + 2 * x, &su, sizeof(su));
                std::memcpy(dv + 2 * x, &sv, sizeof(sv));
            }
        }
        planes[0] = y;
        planes[1] = u;
        planes[2] = v;
        strides[0] = w * 2;
        strides[1] = (w / 2) * 2;
        strides[2] = (w / 2) * 2;
    }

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
    std::string mdcv_;               /* P1-6 MDCV SEI string lifetime */
    std::vector<uint8_t> out_;
    std::vector<uint8_t> p010_; /* P010 -> planar 16-bit staging */
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_x265_encoder(const EncConfig& cfg,
                                                  std::string* reason,
                                                  ucodec_status* status) {
    auto enc = std::make_unique<X265Encoder>(cfg);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

} // namespace ucodec
