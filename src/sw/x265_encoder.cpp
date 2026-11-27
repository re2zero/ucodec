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
 * session, I420 8/10-bit. x265 NAL payloads are Annex-B and are
 * delivered verbatim; pts rides the picture's userData round-trip.
 *
 * P1-7 frame threads. Low latency keeps the wrapper's frameNumThreads
 * = 1: x265 frame threads pipeline pictures, so a count above 1 holds
 * the current picture back until later calls (a 1080p zerolatency
 * session with 2 frame threads delivered 0 of 240 pictures in their
 * own call, measured 2026-11-27) - the low-latency contract forbids
 * it. Recording sessions start from x265's own automatic count
 * (frameNumThreads = 0) capped by the recording frame-pool budget
 * (init): interleaved A/B on a 16-core desktop, 1 -> 4 frame threads
 * took 1080p recording from 42 to 62 fps and 4K from 11.5 to 16 fps,
 * with ~8 resident frames per extra frame thread. A session budget
 * (ucodec_encoder_set_sw_tuning)
 * or UCODEC_ENC_THREADS replaces both defaults.
 *
 * P1-7 tuning: the recording shape (preset, threads, lookahead,
 * bframes) can be overridden per session through
 * ucodec_encoder_set_sw_tuning(); the parameter object is rebuilt and
 * the session reopened while nothing has been coded.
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
 * submission; that picture starts the new session as its IDR.
 *
 * P1-8 rate control: low-latency sessions are constant bitrate. x265
 * 3.5 has no X265_RC_CBR (the enum is ABR/CQP/CRF), its CBR shape is
 * ABR with rc.vbvMaxBitrate equal to the target, so the low-latency
 * profile sets that with a one-second rc.vbvBufferSize. Recording
 * sessions keep plain ABR; ucodec_sw_tuning.vbv_ms adds a VBV there to
 * bound the swing without pinning the bitrate. The buffer never
 * reorders pictures (bf=0 on low latency), so dts == pts is unchanged. */
#include "../encode/encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"
#include "sw_profile.h"

#include <x265.h>

#include <algorithm>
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
        std::string why;
        if (!build_params(&why))
            return fail(reason, UCODEC_ERR_SW_FAILED, why);
        if (!open_encoder(reason, "x265_encoder_open failed")) return UCODEC_ERR_SW_FAILED;
        return UCODEC_OK;
    }

    /* P1-7: (re)build the x265 parameter object from the session config
     * and the accepted tuning. Built into a fresh object and swapped in
     * on success, so a refused preset leaves the session's shape (and
     * params_) untouched. */
    bool build_params(std::string* why) {
        x265_param* p = api_->param_alloc();
        if (!p) {
            *why = "x265 param_alloc failed";
            return false;
        }
        api_->param_default(p);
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
            api_->param_default_preset(p, preset, tune) < 0) {
            *why = std::string("x265 preset rejected: ")
                    + (preset ? preset : tune);
            api_->param_free(p);
            return false;
        }
        /* Row-specific knobs (b-pyramid and friends) after the preset. */
        for (o = cfg_.low_latency ? desc_->sw_ll_opts : desc_->sw_rec_opts;
             o && *o; o += 2) {
            if (std::strcmp(o[0], "preset") == 0 ||
                std::strcmp(o[0], "tune") == 0)
                continue;
            if (api_->param_parse(p, o[0], o[1]) < 0) {
                *why = std::string("x265 option rejected: ") + o[0] + "=" +
                        o[1];
                api_->param_free(p);
                return false;
            }
        }
        apply_rate_control(p);
        p->bRepeatHeaders = 1;   /* wrapper: no GLOBAL_HEADER */
        p->sourceWidth = cfg_.width;
        p->sourceHeight = cfg_.height;
        p->fpsNum = cfg_.fps;
        p->fpsDenom = 1;
        p->frameNumThreads = frame_threads();
        /* Wrapper parses keyint/bframes from the session (libx265.c):
         * gop_size/max_b_frames - the SW wrapper sets 0/3. CSP comes
         * from the pixel format (I420 8-bit). */
        int bframes = cfg_.low_latency ? 0 : 3;
        if (cfg_.sw_tuning.has && cfg_.sw_tuning.bframes >= 0)
            bframes = cfg_.sw_tuning.bframes;
        {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d",
                     cfg_.low_latency ? cfg_.fps * 2 : cfg_.fps * 10);
            api_->param_parse(p, "keyint", buf);
            snprintf(buf, sizeof(buf), "%d", bframes);
            api_->param_parse(p, "bframes", buf);
            /* P1-7: an explicit lookahead overrides the preset's value
             * (x265 medium: 20 frames). */
            if (cfg_.sw_tuning.has && cfg_.sw_tuning.lookahead >= 0) {
                snprintf(buf, sizeof(buf), "%d",
                         cfg_.sw_tuning.lookahead);
                if (api_->param_parse(p, "rc-lookahead", buf) < 0) {
                    *why = "x265 rc-lookahead rejected";
                    api_->param_free(p);
                    return false;
                }
            }
        }
        p->internalCsp = X265_CSP_I420;
        p->internalBitDepth = cfg_.bit_depth; /* 8 or 10 (multilib) */
        /* Wrapper VUI/GOP shape (libx265.c, unconditional fields):
         * video-signal-type present always, full range off for
         * YUV420P, open GOP (no CLOSED_GOP flag), PSNR off. The VUI
         * bits live in the SPS - without them the header mismatches. */
        p->bEnablePsnr = 0;
        p->bOpenGOP = 1;
        p->vui.bEnableVideoSignalTypePresentFlag = 1;
        p->vui.bEnableVideoFullRangeFlag = 0;
        /* P1-6: the requested colour description replaces the wrapper's
         * fixed VUI arm (video signal type stays present, full range and
         * the colour triple follow the caller; HDR10 groups ride the
         * MDCV/CLL strings/fields x265 emits as prefix SEI). */
        if (cfg_.has_color) apply_color(p, cfg_.color);
        /* X265_LOG_INFO = the x265 default: the log level is part of
         * the info-SEI option string, so it changes the bitstream. */
        p->logLevel = X265_LOG_INFO;

        if (params_)
            api_->param_free(params_);
        params_ = p;
        return true;
    }

    ucodec_status set_color_info(const ucodec_color_info& info) override {
        if (submitted_) {
            err_ = "x265 session already coded pictures";
            return UCODEC_ERR_INVALID_ARG;
        }
        cfg_.has_color = true;
        cfg_.color = info;
        apply_color(params_, info);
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

    /* P1-7: rebuild the parameter object with the requested preset /
     * threads / lookahead / bframes and reopen the session. x265 opens
     * eagerly at create, but the public layer guarantees nothing was
     * coded, so the reopen is lossless; queued keyframe requests and a
     * pending bitrate target survive in this object. */
    ucodec_status set_sw_tuning(const SwTuning& tuning) override {
        if (submitted_) {
            err_ = "x265 session already coded pictures";
            return UCODEC_ERR_INVALID_ARG;
        }
        /* One packet per submitted picture is the low-latency contract;
         * x265 frame threads pipeline pictures (see the file comment),
         * so a budget above 1 cannot be honoured there. The session is
         * left untouched. */
        if (cfg_.low_latency && tuning.threads > 1) {
            err_ = "x265 frame threads above 1 delay low-latency delivery";
            ULOG_WARN("x265-direct: %s", err_.c_str());
            return UCODEC_ERR_INVALID_ARG;
        }
        const SwTuning previous = cfg_.sw_tuning;
        cfg_.sw_tuning = tuning;
        std::string why;
        if (!build_params(&why)) {
            cfg_.sw_tuning = previous;
            err_ = why;
            return UCODEC_ERR_INVALID_ARG;
        }
        if (encoder_) {
            api_->encoder_close(encoder_);
            encoder_ = nullptr;
        }
        /* build_params() rebuilt params_ from the session config, so the
         * frame-thread budget has to be applied again (open_encoder). */
        if (!open_encoder(nullptr,
                          "x265_encoder_open(tuning reopen) failed")) {
            return UCODEC_ERR_SW_FAILED;
        }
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
            /* The VBV peak rate and buffer follow the new target. */
            apply_rate_control(params_);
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

    /* P1-8: the VBV buffer duration this session carries. Low latency
     * is CBR-shaped with a one-second buffer; recording has no VBV
     * unless the caller asks for one. */
    int vbv_ms() const {
        if (cfg_.sw_tuning.has && cfg_.sw_tuning.vbv_ms >= 0)
            return cfg_.sw_tuning.vbv_ms;
        return cfg_.low_latency ? sw::kLowLatencyVbvMs : 0;
    }

    /* P1-8: rate-control fields derived from the live target. x265 3.5
     * has no X265_RC_CBR - its CBR shape is ABR with
     * rc.vbvMaxBitrate equal to the target and a finite
     * rc.vbvBufferSize (kbit). The buffer is duration-based so a P1-2
     * retarget keeps the same one-second model at the new bitrate. */
    void apply_rate_control(x265_param* p) const {
        const int target = static_cast<int>(kbps(bitrate_));
        p->rc.bitrate = target;
        p->rc.rateControlMode = X265_RC_ABR;
        const int ms = vbv_ms();
        if (ms > 0) {
            p->rc.vbvMaxBitrate = target;
            p->rc.vbvBufferSize = sw::vbv_kbits(bitrate_, ms);
            p->rc.vbvBufferInit = 0.9; /* x265 default */
        } else {
            /* No VBV: pure ABR (the historical recording shape). */
            p->rc.vbvMaxBitrate = 0;
            p->rc.vbvBufferSize = 0;
        }
    }

    /* Opens params_ and keeps the recording default inside the frame-pool
     * budget. frameNumThreads = 0 is x265's own automatic choice: ask
     * the open encoder what it resolved to (x265_encoder_parameters
     * reports the live value) and reopen with the budget's count when
     * the automatic one exceeds the recording frame-pool budget. Only
     * the recording default takes that path (the low-latency profile and
     * session budgets carry explicit counts); the read-back uses a
     * scratch object so params_ keeps its exact shape and every later
     * reopen (colour, bitrate restart) resolves the same automatic count
     * again. Fails through fail() with `what`; the session is then
     * closed and the next submission retries the open. */
    bool open_encoder(std::string* reason, const char* what) {
        encoder_ = api_->encoder_open(params_);
        if (!encoder_) {
            fail(reason, UCODEC_ERR_SW_FAILED, what);
            return false;
        }
        if (params_->frameNumThreads == 0) {
            int resolved = 0;
            if (x265_param* live = api_->param_alloc()) {
                api_->encoder_parameters(encoder_, live);
                resolved = live->frameNumThreads;
                api_->param_free(live);
            }
            const int budget =
                sw::recording_frame_threads(cfg_.width, cfg_.height);
            if (resolved > budget) {
                api_->encoder_close(encoder_);
                encoder_ = nullptr;
                params_->frameNumThreads = budget;
                encoder_ = api_->encoder_open(params_);
                if (!encoder_) {
                    fail(nullptr, UCODEC_ERR_SW_FAILED,
                         "x265_encoder_open(frame-thread budget) failed");
                    return false;
                }
            }
        }
        return true;
    }

    /* P1-6: raw H.273/SEI values in, x265 VUI + HDR10 SEI fields out.
     * masteringDisplayColorVolume keeps the SEI's own units (0.00002 for
     * the chromaticity coordinates, 0.0001 cd/m^2 for the luminances);
     * maxCLL/maxFall are cd/m^2. The string must outlive encoder_open,
     * which is why it lives in a member. */
    void apply_color(x265_param* p, const ucodec_color_info& info) {
        p->vui.bEnableVideoSignalTypePresentFlag = 1;
        p->vui.bEnableVideoFullRangeFlag = info.range;
        p->vui.bEnableColorDescriptionPresentFlag = 1;
        p->vui.colorPrimaries = info.primaries;
        p->vui.transferCharacteristics = info.transfer;
        p->vui.matrixCoeffs = info.matrix;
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
            p->masteringDisplayColorVolume = mdcv_.c_str();
        } else {
            mdcv_.clear();
            p->masteringDisplayColorVolume = nullptr;
        }
        if (info.content_light_level_present) {
            p->maxCLL =
                static_cast<uint16_t>(info.max_content_light_level);
            p->maxFALL =
                static_cast<uint16_t>(info.max_pic_average_light_level);
        } else {
            p->maxCLL = 0;
            p->maxFALL = 0;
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

    /* P1-7: frame threads for the parameter object.
     *  - a session budget (tuning.threads) is an upper bound and is
     *    capped at X265_MAX_FRAME_THREADS: x265 refuses to open above
     *    its maximum (17 returns NULL, measured), and the first shape of
     *    this setter closed the working encoder before that failure.
     *  - UCODEC_ENC_THREADS keeps its historic process override (the
     *    wrapper's "frame-threads=1" shape was the unset default).
     *  - otherwise the low-latency profile keeps 1 and the recording
     *    profile leaves the choice to x265 (0), which init() caps by the
     *    frame-pool budget. */
    int frame_threads() const {
        if (cfg_.sw_tuning.has && cfg_.sw_tuning.threads > 0)
            return std::min(cfg_.sw_tuning.threads, sw::kX265MaxFrameThreads);
        if (const char* t = ::getenv("UCODEC_ENC_THREADS"))
            if (std::atoi(t) > 0)
                return std::min(std::atoi(t), sw::kX265MaxFrameThreads);
        return cfg_.low_latency ? 1 : 0;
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
