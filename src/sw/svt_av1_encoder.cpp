// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Direct SVT-AV1 engine: the av1 software encoder bound to libSvtAv1Enc.
 * Fills the "svt-av1" chain slot (the software tail of the av1 encode
 * chain). Input is 8-bit YUV420P or, for a 10-bit session (P1-5b),
 * planar 16-bit samples (UCODEC_FMT_YUV420P10) / P010 converted to that
 * layout; output is the low-overhead OBU stream the encoder produces,
 * delivered verbatim.
 *
 * Input lifetime: svt_av1_enc_send_picture() copies the application
 * planes into the library's own picture buffers before it returns
 * (EbEncHandle.c: copy_input_buffer -> copy_frame_buffer, SVT-AV1 1.7).
 * There is no input-buffer release callback because no retention is
 * required: the staging buffer can be released as soon as send returns,
 * which keeps the engine's RSS flat over long encodes.
 *
 * P1-2 bitrate retarget: svt_av1_enc_set_parameter() mid-session returns
 * EB_ErrorNone but keeps the old target (measured 2026-11-25: identical
 * output at 200 kbps and 4 Mbps), so a retarget restarts the session the
 * same way a keyframe request does: drain, reopen with the new target,
 * and let the next picture start the new session as its key picture. */
#include "../encode/encoder_impl.h"

#include "../common/codec_table.h"
#include "../common/uc_log.h"
#include "sw_profile.h"

#include <svt-av1/EbSvtAv1Enc.h>
#include <svt-av1/EbSvtAv1Metadata.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace ucodec {

namespace {

/* EbSvtAv1MasteringDisplayInfo carries the AV1 metadata OBU's
 * big-endian byte image (the header documents the fields as BE and the
 * encoder copies them verbatim). These produce the field value whose
 * in-memory bytes are big-endian. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
uint16_t be16(uint16_t v) { return v; }
uint32_t be32(uint32_t v) { return v; }
#else
uint16_t be16(uint16_t v) { return __builtin_bswap16(v); }
uint32_t be32(uint32_t v) { return __builtin_bswap32(v); }
#endif

/* The public struct uses the H.264/H.265 SEI units (chromaticity in
 * 0.00002, luminance in 0.0001 cd/m^2); the AV1 HDR_MDCV OBU uses 0.16
 * fixed point for the chromaticities and 24.8 / 18.14 fixed point for
 * max/min luminance (AV1 5.8.3). Round to nearest so a public
 * description round-trips through the AV1 metadata. */
uint16_t sei_chroma_to_av1(int v) {
    const long long n =
        (static_cast<long long>(v) * 65536 + 25000) / 50000;
    return be16(static_cast<uint16_t>(n > 65535 ? 65535 : n));
}
uint32_t sei_luminance_to_av1(int v, int scale) {
    const long long n =
        (static_cast<long long>(v) * scale + 5000) / 10000;
    return be32(static_cast<uint32_t>(
        n > 0xffffffffLL ? 0xffffffffLL : (n < 0 ? 0 : n)));
}

class SvtAv1Encoder final : public IEncoderImpl {
public:
    explicit SvtAv1Encoder(const EncConfig& cfg)
        : cfg_(cfg), bitrate_(cfg.bitrate) {}

    ucodec_status init(std::string* reason) {
        desc_ = find_codec(cfg_.codec);
        if (cfg_.codec != "av1" || !desc_) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "svt-av1 engine serves av1 only");
        }
        if (cfg_.bit_depth != 8 && cfg_.bit_depth != 10) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "svt-av1 engine serves 8/10-bit av1 only");
        }
        return open_session(reason);
    }

    ~SvtAv1Encoder() override { close_session(); }

    bool accepts_format(int fmt) const override {
        if (cfg_.bit_depth == 10)
            return fmt == UCODEC_FMT_YUV420P10 || fmt == UCODEC_FMT_P010;
        return fmt == UCODEC_FMT_YUV420P;
    }

    ucodec_status encode_ram(const ucodec_frame* frame, PacketCb cb,
                             void* user) override {
        if (!frame || !frame->data[0]) return UCODEC_ERR_INVALID_ARG;
        if (frame->width != cfg_.width || frame->height != cfg_.height)
            return fail(nullptr, UCODEC_ERR_INVALID_ARG,
                        "frame size does not match encoder config");
        const bool ten_bit = cfg_.bit_depth == 10;
        if (!accepts_format(frame->format))
            return fail(nullptr, UCODEC_ERR_INVALID_ARG,
                        ten_bit ? "10-bit svt-av1 session accepts "
                                  "YUV420P10/P010 only"
                                : "svt-av1 engine accepts YUV420P only");

        const int w = frame->width;
        const int h = frame->height;
        if (w <= 0 || h <= 0 || (w & 1) || (h & 1))
            return fail(nullptr, UCODEC_ERR_INVALID_ARG,
                        "svt-av1 needs even dimensions");

        if (ten_bit && (!frame->data[1] ||
                        (frame->format == UCODEC_FMT_YUV420P10 &&
                         !frame->data[2]))) {
            return fail(nullptr, UCODEC_ERR_INVALID_ARG,
                        "10-bit svt-av1 input needs all planes");
        }
        /* A failed bitrate reopen leaves the session closed; retry the
         * open here so the session either recovers or reports honestly. */
        if (!enc_) {
            std::string reopen_reason;
            if (open_session(&reopen_reason) != UCODEC_OK) {
                return fail(nullptr, UCODEC_ERR_SW_FAILED,
                            "svt-av1 session reopen failed: " +
                                reopen_reason);
            }
        }

        /* P1-1: SVT-AV1 1.7 has no working in-session force point.
         * config.force_key_frames is refused outside RA+CRF/CQP
         * ("Force key frame is only supported with RA CRF/CQP mode"),
         * and a picture-level EB_AV1_KEY_PICTURE without it is ignored
         * (measured: the packet for the requested pts came back
         * non-key). A fresh session always starts on a key picture, so
         * restart at this frame: drain the current session first (its
         * buffered packets are delivered in decode order through the
         * caller's callback), then open a new one and submit this frame
         * as its first picture.
         *
         * P1-2 uses the same restart for a bitrate retarget (the
         * mid-session set_parameter call is a measured no-op): the new
         * session's config carries the queued target and its first
         * picture is a key picture, satisfying a queued keyframe request
         * at the same time. */
        if (pending_keyframes_ != 0 || pending_bitrate_ != 0) {
            const ucodec_status fst = flush_session(cb, user);
            if (fst != UCODEC_OK) return fst;
            close_session();
            if (pending_bitrate_ != 0) {
                bitrate_ = pending_bitrate_;
                pending_bitrate_ = 0;
            }
            std::string restart_reason;
            if (open_session(&restart_reason) != UCODEC_OK) {
                return fail(nullptr, UCODEC_ERR_SW_FAILED,
                            "svt-av1 session restart failed: " +
                                restart_reason);
            }
            if (pending_keyframes_ != 0) --pending_keyframes_;
        }

        auto pending = std::make_unique<Pending>();
        /* Sample width follows the session depth: 8-bit planes are one
         * byte per sample, 10-bit planes are 16-bit little-endian with
         * the 10 significant bits in the low bits. SVT's EbSvtIOFormat
         * strides are in SAMPLES, not bytes (its copy_input_buffer walks
         * uint16_t rows by stride; FFmpeg's libsvtav1 divides linesize
         * for 10-bit) - the same numbers as the 8-bit byte strides. */
        const int bps = ten_bit ? 2 : 1;
        const size_t y_size = static_cast<size_t>(w) * h * bps;
        const size_t c_size = static_cast<size_t>(w / 2) * (h / 2) * bps;
        pending->buffer.resize(y_size + 2 * c_size);
        uint8_t* y = pending->buffer.data();
        uint8_t* u = y + y_size;
        uint8_t* v = u + c_size;
        const size_t y_row = static_cast<size_t>(w) * bps;      /* bytes */
        const size_t c_row = static_cast<size_t>(w / 2) * bps;  /* bytes */
        if (ten_bit && frame->format == UCODEC_FMT_P010) {
            /* P010 (10 bits high, UV interleaved) -> planar low bits. */
            for (int row = 0; row < h; ++row) {
                const uint8_t* src = frame->data[0] +
                    static_cast<size_t>(row) * frame->linesize[0];
                uint8_t* dst = y + static_cast<size_t>(row) * y_row;
                for (int x = 0; x < w; ++x) {
                    uint16_t s = 0;
                    std::memcpy(&s, src + 2 * x, sizeof(s));
                    s = static_cast<uint16_t>(s >> 6);
                    std::memcpy(dst + 2 * x, &s, sizeof(s));
                }
            }
            for (int row = 0; row < h / 2; ++row) {
                const uint8_t* src = frame->data[1] +
                    static_cast<size_t>(row) * frame->linesize[1];
                uint8_t* du = u + static_cast<size_t>(row) * c_row;
                uint8_t* dv = v + static_cast<size_t>(row) * c_row;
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
        } else {
            for (int row = 0; row < h; ++row)
                std::memcpy(y + static_cast<size_t>(row) * y_row,
                            frame->data[0] +
                                static_cast<size_t>(row) * frame->linesize[0],
                            y_row);
            for (int row = 0; row < h / 2; ++row) {
                std::memcpy(u + static_cast<size_t>(row) * c_row,
                            frame->data[1] +
                                static_cast<size_t>(row) * frame->linesize[1],
                            c_row);
                std::memcpy(v + static_cast<size_t>(row) * c_row,
                            frame->data[2] +
                                static_cast<size_t>(row) * frame->linesize[2],
                            c_row);
            }
        }
        pending->input.luma = y;
        pending->input.cb = u;
        pending->input.cr = v;
        pending->input.y_stride = static_cast<uint32_t>(w);
        pending->input.cb_stride = static_cast<uint32_t>(w / 2);
        pending->input.cr_stride = static_cast<uint32_t>(w / 2);
        pending->input.width = static_cast<uint32_t>(w);
        pending->input.height = static_cast<uint32_t>(h);
        pending->input.color_fmt = EB_YUV420;
        pending->input.bit_depth = ten_bit ? EB_TEN_BIT : EB_EIGHT_BIT;

        pending->header.size = sizeof(EbBufferHeaderType);
        pending->header.p_buffer =
            reinterpret_cast<uint8_t*>(&pending->input);
        pending->header.n_filled_len = 0;
        pending->header.pts = frame->pts;
        pending->header.dts = frame->pts;
        pending->header.pic_type = EB_AV1_INVALID_PICTURE;

        if (svt_av1_enc_send_picture(enc_, &pending->header) !=
            EB_ErrorNone) {
            return fail(nullptr, UCODEC_ERR_SW_FAILED,
                        "svt_av1_enc_send_picture failed");
        }
        submitted_frames_ = true;
        /* The library copied the planes inside send_picture; the staging
         * buffer dies with `pending` at the end of this call. */
        return drain(cb, user, false);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        return flush_session(cb, user);
    }

    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "svt-av1"; }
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
        if (!submitted_frames_) {
            /* Nothing buffered yet: reopen right here, no packet callback
             * is needed because there is nothing to drain. The fresh
             * session's first picture is a key picture, which satisfies a
             * queued request instead of forcing a second restart. */
            close_session();
            bitrate_ = bps;
            std::string reason;
            if (open_session(&reason) != UCODEC_OK) {
                return fail(nullptr, UCODEC_ERR_SW_FAILED,
                            "svt-av1 reopen for bitrate failed: " + reason);
            }
            if (pending_keyframes_ != 0) --pending_keyframes_;
            return UCODEC_OK;
        }
        pending_bitrate_ = bps;
        return UCODEC_OK;
    }

    /* P1-6: the colour description is written at session open (sequence
     * header + metadata OBUs), so reopen with it. No picture was
     * submitted (public contract); the queued keyframe/bitrate requests
     * live in this object and survive. */
    ucodec_status set_color_info(const ucodec_color_info& info) override {
        if (submitted_frames_)
            return fail(nullptr, UCODEC_ERR_INVALID_ARG,
                        "svt-av1 session already coded pictures");
        cfg_.has_color = true;
        cfg_.color = info;
        close_session();
        std::string reason;
        if (open_session(&reason) != UCODEC_OK)
            return fail(nullptr, UCODEC_ERR_SW_FAILED,
                        "svt-av1 color reopen failed: " + reason);
        return UCODEC_OK;
    }

    /* P1-7: the knobs SVT-AV1 actually has are the preset (enc_mode)
     * and the logical processors (threads). It has no lookahead or
     * consecutive-B-frame knob in this integration: the prediction
     * structure is pred_structure + hierarchical_levels, and cutting
     * look_ahead_distance below the mini-GOP changes the encode shape
     * rather than trading quality (1080p preset 6 - the default when
     * this was measured - 4 logical processors: 23 fps with the default
     * / 32 / 40 frames, 13 fps with 20 or less and a different tool set
     * - measured 2026-11-27). A recording
     * session that asks for either is refused whole; a low-latency
     * session already encodes without lookahead or B pictures, so
     * asking for 0 there is vacuous and accepted.
     *
     * P1-8: SVT-AV1 1.7 has no VBV buffer knob - upstream removed
     * vbv_bufsize in 1.5.0 (the header still carries it behind a
     * version guard that never compiles in). Its rate control is the
     * profile's CBR (low latency) / VBR (recording) with the target
     * bitrate, so a vbv_ms request is refused whole rather than
     * silently ignored. */
    ucodec_status set_sw_tuning(const SwTuning& tuning) override {
        if (submitted_frames_)
            return fail(nullptr, UCODEC_ERR_INVALID_ARG,
                        "svt-av1 session already coded pictures");
        const bool recording = !cfg_.low_latency;
        if (tuning.lookahead > 0 || (recording && tuning.lookahead == 0) ||
            tuning.bframes > 0 || (recording && tuning.bframes == 0) ||
            tuning.vbv_ms >= 0) {
            err_ = "svt-av1 has no lookahead/bframes/vbv knob (pred_structure "
                   "and hierarchical_levels fix the GOP shape; vbv_bufsize "
                   "was removed in SVT-AV1 1.5)";
            ULOG_INFO("svt-av1-direct: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        int mode = 0;
        if (!tuning.preset.empty() &&
            (!sw::parse_decimal(tuning.preset, &mode) ||
             mode > sw::kSvtMaxEncMode)) {
            err_ = "svt-av1 preset is the enc_mode 0.." +
                   std::to_string(sw::kSvtMaxEncMode);
            ULOG_WARN("svt-av1-direct: %s", err_.c_str());
            return UCODEC_ERR_INVALID_ARG;
        }
        const SwTuning previous = cfg_.sw_tuning;
        cfg_.sw_tuning = tuning;
        close_session();
        std::string reason;
        if (open_session(&reason) != UCODEC_OK) {
            /* The previous shape goes back so the next submission (which
             * reopens a closed session) runs the shape that was accepted
             * before this call. */
            cfg_.sw_tuning = previous;
            return fail(nullptr, UCODEC_ERR_SW_FAILED,
                        "svt-av1 tuning reopen failed: " + reason);
        }
        return UCODEC_OK;
    }

private:
    struct Pending {
        std::vector<uint8_t> buffer;
        EbSvtIOFormat input{};
        EbBufferHeaderType header{};
    };

    /* Engine enc_mode: a session tuning preset (P1-7, the decimal
     * enc_mode "0".."13") replaces the codec row's preset. The tuning
     * was validated when it was accepted; an unparsable value here is a
     * caller bug surfaced as a create failure (the P1-3 rebuild hands
     * EncConfig to a fresh engine). */
    ucodec_status preset(int* mode, std::string* why) {
        if (cfg_.sw_tuning.has && !cfg_.sw_tuning.preset.empty()) {
            if (!sw::parse_decimal(cfg_.sw_tuning.preset, mode) ||
                *mode > sw::kSvtMaxEncMode) {
                *why = "svt-av1 tuning preset is not an enc_mode 0.." +
                       std::to_string(sw::kSvtMaxEncMode);
                return UCODEC_ERR_INVALID_ARG;
            }
            return UCODEC_OK;
        }
        const char* const* o = cfg_.low_latency ? desc_->sw_ll_opts
                                                : desc_->sw_rec_opts;
        for (; o && *o; o += 2) {
            if (std::strcmp(o[0], "preset") == 0) {
                *mode = std::atoi(o[1]);
                return UCODEC_OK;
            }
        }
        *mode = cfg_.low_latency ? 10 : 6;
        return UCODEC_OK;
    }

    /* P1-7 logical processors. A session budget (tuning.threads) is an
     * upper bound SVT applies itself (4..256 all open, measured);
     * UCODEC_ENC_THREADS keeps its process override role. Without
     * either, low latency leaves the choice to SVT (0) and recording is
     * bounded by kSvtRecordingMaxLogicalProcessors: SVT's memory steps
     * up with every group of four logical processors while its
     * throughput does not follow (1080p preset 6 - the default when
     * this was measured - moving content, interleaved A/B on a 16-core
     * desktop: 12.9 fps / 2.54 GB at 16, 12.3 fps / 1.44 GB at 4; 4K
     * peak 6.4 GB -> 3.6 GB). */
    int logical_processors() const {
        if (cfg_.sw_tuning.has && cfg_.sw_tuning.threads > 0)
            return cfg_.sw_tuning.threads;
        if (const char* t = ::getenv("UCODEC_ENC_THREADS"))
            return std::max(0, std::atoi(t));
        if (cfg_.low_latency) return 0;
        unsigned cores = std::thread::hardware_concurrency();
        if (cores == 0) cores = 1;
        return static_cast<int>(
            std::min<unsigned>(cores, sw::kSvtRecordingMaxLogicalProcessors));
    }

    /* One SVT session = one open encoder. P1-1 restarts it in place (a
     * fresh session begins on a key picture), so open/close are
     * separable from the engine's lifetime. */
    ucodec_status open_session(std::string* reason) {
        EbSvtAv1EncConfiguration config{};
        if (svt_av1_enc_init_handle(&enc_, nullptr, &config) != EB_ErrorNone ||
            !enc_) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "svt_av1_enc_init_handle failed");
        }
        int enc_mode = 0;
        {
            std::string why;
            const ucodec_status pst = preset(&enc_mode, &why);
            if (pst != UCODEC_OK) return fail(reason, pst, why);
        }
        config.enc_mode = static_cast<int8_t>(enc_mode);
        config.source_width = static_cast<uint32_t>(cfg_.width);
        config.source_height = static_cast<uint32_t>(cfg_.height);
        config.frame_rate_numerator = static_cast<uint32_t>(cfg_.fps);
        config.frame_rate_denominator = 1;
        /* P1-5b: 10-bit sessions raise both the encoder depth and the
         * input sample depth; the input face is planar 16-bit with the
         * 10 significant bits in the low bits (EB_TEN_BIT). */
        config.encoder_bit_depth = static_cast<uint32_t>(cfg_.bit_depth);
        config.encoder_color_format = EB_YUV420;
        config.rate_control_mode = cfg_.low_latency
                                       ? SVT_AV1_RC_MODE_CBR
                                       : SVT_AV1_RC_MODE_VBR;
        config.target_bit_rate = static_cast<uint32_t>(
            bitrate_ > 0 ? bitrate_ : 2000000);
        config.intra_period_length =
            cfg_.fps > 0 ? cfg_.fps * (cfg_.low_latency ? 2 : 10) : 250;
        config.pred_structure = cfg_.low_latency
                                    ? SVT_AV1_PRED_LOW_DELAY_P
                                    : SVT_AV1_PRED_RANDOM_ACCESS;
        config.hierarchical_levels = cfg_.low_latency ? 0 : 5;
        config.logical_processors =
            static_cast<uint32_t>(logical_processors());
        config.channel_id = 0;
        config.active_channel_count = 1;
        /* P1-6: AV1 carries the raw H.273 triple in the sequence header
         * and the HDR10 groups as HDR_CLL/HDR_MDCV metadata OBUs.
         * EbSvtAv1MasteringDisplayInfo is documented as "values are
         * stored in BE format" and the encoder copies those bytes into
         * the metadata OBU verbatim (measured 2026-11-27: host-order
         * fields produced byte-swapped OBU payloads), so the fields get
         * the big-endian byte image of the raw SEI units. */
        if (cfg_.has_color) {
            config.color_description_present_flag = 1;
            config.color_primaries =
                static_cast<EbColorPrimaries>(cfg_.color.primaries);
            config.transfer_characteristics =
                static_cast<EbTransferCharacteristics>(cfg_.color.transfer);
            config.matrix_coefficients =
                static_cast<EbMatrixCoefficients>(cfg_.color.matrix);
            config.color_range = cfg_.color.range ? EB_CR_FULL_RANGE
                                                   : EB_CR_STUDIO_RANGE;
            if (cfg_.color.mastering_display_present) {
                EbSvtAv1MasteringDisplayInfo& m = config.mastering_display;
                /* Struct order is R, G, B; the API/SEI order is G, B, R. */
                m.g.x = sei_chroma_to_av1(cfg_.color.display_primaries_x[0]);
                m.g.y = sei_chroma_to_av1(cfg_.color.display_primaries_y[0]);
                m.b.x = sei_chroma_to_av1(cfg_.color.display_primaries_x[1]);
                m.b.y = sei_chroma_to_av1(cfg_.color.display_primaries_y[1]);
                m.r.x = sei_chroma_to_av1(cfg_.color.display_primaries_x[2]);
                m.r.y = sei_chroma_to_av1(cfg_.color.display_primaries_y[2]);
                m.white_point.x =
                    sei_chroma_to_av1(cfg_.color.white_point_x);
                m.white_point.y =
                    sei_chroma_to_av1(cfg_.color.white_point_y);
                /* 24.8 and 18.14 fixed point. */
                m.max_luma = sei_luminance_to_av1(cfg_.color.max_luminance,
                                                  256);
                m.min_luma = sei_luminance_to_av1(cfg_.color.min_luminance,
                                                  16384);
            }
            if (cfg_.color.content_light_level_present) {
                /* Unlike the MDCV struct, the CLL fields are copied
                 * without a swap (measured: host order landed in the OBU
                 * little-endian); store the BE byte image so the OBU
                 * carries the spec's big-endian values. */
                config.content_light_level.max_cll = be16(
                    static_cast<uint16_t>(cfg_.color.max_content_light_level));
                config.content_light_level.max_fall = be16(
                    static_cast<uint16_t>(
                        cfg_.color.max_pic_average_light_level));
            }
        }
        if (svt_av1_enc_set_parameter(enc_, &config) != EB_ErrorNone) {
            /* LOW_DELAY_P is marked inactive in newer headers; the B
             * low-delay structure with flat hierarchy is the supported
             * no-reorder shape. Retry once before failing. */
            if (cfg_.low_latency) {
                config.pred_structure = SVT_AV1_PRED_LOW_DELAY_B;
                config.hierarchical_levels = 0;
                if (svt_av1_enc_set_parameter(enc_, &config) !=
                    EB_ErrorNone) {
                    return fail(reason, UCODEC_ERR_SW_FAILED,
                                "svt_av1_enc_set_parameter failed");
                }
            } else {
                return fail(reason, UCODEC_ERR_SW_FAILED,
                            "svt_av1_enc_set_parameter failed");
            }
        }
        if (svt_av1_enc_init(enc_) != EB_ErrorNone) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        "svt_av1_enc_init failed");
        }
        submitted_frames_ = false;
        return UCODEC_OK;
    }

    void close_session() {
        if (!enc_) return;
        svt_av1_enc_deinit(enc_);
        svt_av1_enc_deinit_handle(enc_);
        enc_ = nullptr;
        submitted_frames_ = false;
    }

    ucodec_status flush_session(PacketCb cb, void* user) {
        if (!enc_) return UCODEC_OK;
        /* A session that never accepted a picture has nothing to drain.
         * SVT-AV1 1.7's EOS path never becomes ready in this shape: the
         * EOS header is accepted, no output packet is ever queued, and
         * the blocking get_packet the normal flush uses waits forever
         * (measured: a fresh av1 session + flush does not return in 20 s;
         * a session with frames flushes normally). Answer the empty
         * flush without touching the encoder, so a later encode call
         * still works. */
        if (!submitted_frames_) return UCODEC_OK;
        EbBufferHeaderType eos{};
        eos.size = sizeof(EbBufferHeaderType);
        eos.p_buffer = nullptr;
        eos.n_filled_len = 0;
        eos.flags = EB_BUFFERFLAG_EOS;
        if (svt_av1_enc_send_picture(enc_, &eos) != EB_ErrorNone)
            return fail(nullptr, UCODEC_ERR_SW_FAILED,
                        "svt_av1_enc_send_picture(EOS) failed");
        return drain(cb, user, true);
    }

    ucodec_status drain(PacketCb cb, void* user, bool send_done) {
        while (true) {
            EbBufferHeaderType* out = nullptr;
            const EbErrorType err = svt_av1_enc_get_packet(
                enc_, &out, send_done ? 1 : 0);
            if (err == EB_NoErrorEmptyQueue) return UCODEC_OK;
            if (err != EB_ErrorNone || !out) {
                return fail(nullptr, UCODEC_ERR_SW_FAILED,
                            "svt_av1_enc_get_packet failed");
            }
            if (cb && out->p_buffer && out->n_filled_len > 0) {
                const int key =
                    out->pic_type == EB_AV1_KEY_PICTURE ? 1 : 0;
                cb(out->p_buffer, static_cast<int>(out->n_filled_len),
                   out->pts, out->dts, key, user);
            }
            svt_av1_enc_release_out_buffer(&out);
        }
    }

    ucodec_status fail(std::string* reason, ucodec_status st,
                       const std::string& msg) {
        err_ = msg;
        if (reason) *reason = msg;
        ULOG_WARN("svt-av1-direct: %s", msg.c_str());
        return st;
    }

    EncConfig cfg_;
    const CodecDesc* desc_ = nullptr;
    EbComponentType* enc_ = nullptr;
    bool submitted_frames_ = false; /* flush fast-path: nothing to drain */
    int64_t bitrate_ = 0;            /* target the open session carries */
    int64_t pending_bitrate_ = 0;    /* P1-2 restart queued for next submit */
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    std::string err_;
};

} // namespace

std::unique_ptr<IEncoderImpl> create_svtav1_encoder(const EncConfig& cfg,
                                                    std::string* reason,
                                                    ucodec_status* status) {
    auto enc = std::make_unique<SvtAv1Encoder>(cfg);
    const ucodec_status st = enc->init(reason);
    if (st != UCODEC_OK) {
        if (status) *status = st;
        return nullptr;
    }
    return enc;
}

} // namespace ucodec
