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
 * P1-5c 10-bit: VP9 Profile 2. libvpx needs the profile set explicitly
 * (its default profile 0 refuses high-bit-depth input at enc_init -
 * measured 2026-11-26), g_bit_depth/g_input_bit_depth 10 and
 * VPX_CODEC_USE_HIGHBITDEPTH; frames are wrapped as I42016 (planar
 * 16-bit, 10 significant bits in the LOW bits). UCODEC_FMT_P010 (10
 * bits in the high bits, interleaved UV) is converted into a planar
 * staging buffer. A linked libvpx without CONFIG_VP9_HIGHBITDEPTH
 * lacks VPX_CODEC_CAP_HIGHBITDEPTH and refuses the depth honestly.
 *
 * P1-2 bitrate retarget: vpx_codec_enc_config_set() applies
 * rc_target_bitrate in place (measured 2026-11-25: the next window
 * follows the new target, pts/DPB continue, no forced key frame).
 *
 * P1-8 rate control: low-latency sessions run VPX_CBR with a
 * one-second decoder buffer; recording keeps VPX_VBR, and
 * ucodec_sw_tuning.vbv_ms adds a bounded buffer there without pinning
 * the bitrate. libvpx expresses the buffer in milliseconds, so a P1-2
 * retarget keeps the same one-second model at the new bitrate.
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
#include "sw_profile.h"

#include <vpx/vpx_encoder.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>

#include <algorithm>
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

/* libvpx's error detail is optional: vpx_codec_error_detail() answers
 * NULL when the failure carries no extra text, and concatenating that
 * into a std::string is strlen(NULL) - a decode failure without detail
 * crashed the whole process (caught by AddressSanitizer, P1-7). Fall
 * back to the error code name so a library failure is always a status,
 * never a crash. */
std::string vpx_status_text(vpx_codec_ctx_t& ctx) {
    const char* detail = vpx_codec_error_detail(&ctx);
    if (detail && *detail) return detail;
    /* vpx_codec_error() is the context's error descriptor string. */
    const char* text = vpx_codec_error(&ctx);
    return text && *text ? text : "libvpx error";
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
        if (cfg_.bit_depth != 8 && cfg_.bit_depth != 10) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "vpx engine serves 8/10-bit vp9 only");
        }
        /* P1-5c: VP9 Profile 2 is the 10-bit 4:2:0 profile. libvpx
         * requires the profile to be set explicitly - its default
         * profile 0 refuses high-bit-depth input at enc_init ("Codec
         * high bit-depth not supported in profile < 2", probe
         * 2026-11-26). A build without CONFIG_VP9_HIGHBITDEPTH lacks
         * the capability flag and is refused honestly. */
        if (cfg_.bit_depth == 10 &&
            !(vpx_codec_get_caps(vpx_codec_vp9_cx()) &
              VPX_CODEC_CAP_HIGHBITDEPTH)) {
            return fail(reason, UCODEC_ERR_UNSUPPORTED,
                        "linked libvpx has no high-bit-depth vp9 encoder");
        }
        vpx_codec_err_t err = vpx_codec_enc_config_default(
            vpx_codec_vp9_cx(), &enccfg_, 0);
        if (err != VPX_CODEC_OK) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        std::string("enc_config_default: ") +
                            vpx_codec_err_to_string(err));
        }
        if (cfg_.bit_depth == 10) {
            enccfg_.g_profile = 2; /* Profile 2: 10-bit 4:2:0 */
            enccfg_.g_bit_depth = VPX_BITS_10;
            enccfg_.g_input_bit_depth = 10;
        }
        enccfg_.g_w = static_cast<unsigned int>(cfg_.width);
        enccfg_.g_h = static_cast<unsigned int>(cfg_.height);
        enccfg_.g_timebase.num = 1;
        enccfg_.g_timebase.den = static_cast<unsigned int>(cfg_.fps);
        enccfg_.g_threads = vpx_threads();
        apply_rate_control(&enccfg_);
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
                               cfg_.bit_depth == 10
                                   ? VPX_CODEC_USE_HIGHBITDEPTH
                                   : 0) != VPX_CODEC_OK) {
            return fail(reason, UCODEC_ERR_SW_FAILED,
                        std::string("vpx_codec_enc_init: ") +
                            vpx_status_text(encoder_));
        }
        vpx_codec_control(&encoder_, VP8E_SET_CPUUSED, cpu_used_);
        /* P1-6: VP9's colour_config carries the 3-bit color_space enum
         * (plus range), not the raw H.273 triple, so only the
         * combinations that enum names are representable; anything else
         * is refused as a whole. HDR10 static metadata has no in-band
         * VP9 carriage either (it is a container property). */
        if (cfg_.has_color) {
            std::string why;
            const int cs = color_space_for(cfg_.color, &why);
            if (cs < 0) {
                vpx_codec_destroy(&encoder_);
                return fail(reason, UCODEC_ERR_UNSUPPORTED, why);
            }
            if (!apply_color_controls(&encoder_, cs, cfg_.color.range)) {
                vpx_codec_destroy(&encoder_);
                return fail(reason, UCODEC_ERR_SW_FAILED, err_);
            }
            color_space_ = cs;
        }
        return UCODEC_OK;
    }

    ucodec_status set_color_info(const ucodec_color_info& info) override {
        std::string why;
        const int cs = color_space_for(info, &why);
        if (cs < 0) {
            err_ = why;
            return UCODEC_ERR_UNSUPPORTED;
        }
        cfg_.has_color = true;
        cfg_.color = info;
        color_space_ = cs;
        /* The colour_config is written by libvpx from the session's
         * colour settings, so the session is rebuilt; no picture exists
         * yet (public contract), the queued requests live in this object. */
        vpx_codec_destroy(&encoder_);
        std::memset(&encoder_, 0, sizeof(encoder_));
        if (vpx_codec_enc_init(&encoder_, vpx_codec_vp9_cx(), &enccfg_,
                               cfg_.bit_depth == 10
                                   ? VPX_CODEC_USE_HIGHBITDEPTH
                                   : 0) != VPX_CODEC_OK) {
            return fail(nullptr, UCODEC_ERR_SW_FAILED,
                        std::string("vpx_codec_enc_init(color reopen): ") +
                            vpx_status_text(encoder_));
        }
        vpx_codec_control(&encoder_, VP8E_SET_CPUUSED, cpu_used_);
        if (!apply_color_controls(&encoder_, cs, info.range))
            return fail(nullptr, UCODEC_ERR_SW_FAILED, err_);
        return UCODEC_OK;
    }

    /* P1-7: the VP9 encoder's real knobs. threads is libvpx's g_threads
     * (row/tile parallelism; bit-exact for every count: 1/4/16 threads
     * produce identical output on 1080p/4K content, measured
     * 2026-11-27), preset is the decimal VP8E_SET_CPUUSED speed
     * "0".."8" (VP9 has no named presets), and lookahead is
     * g_lag_in_frames. VP9 has no consecutive-B-frame knob: a positive
     * bframes count is refused whole (0 is vacuously true - VP9 never
     * reorders). The
     * thread count and the lag are fixed at vpx_codec_enc_init, so the
     * session is reopened; no picture was coded (public contract) and
     * the queued keyframe requests live in this object. */
    ucodec_status set_sw_tuning(const SwTuning& tuning) override {
        /* VP9 never reorders (no consecutive B pictures on any profile),
         * so "0 B-frames" is vacuously true; a positive count is a knob
         * libvpx does not have. */
        if (tuning.bframes > 0) {
            err_ = "vp9 has no bframes knob (no consecutive B frames)";
            ULOG_INFO("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_UNSUPPORTED;
        }
        int cpu = -1;
        if (!tuning.preset.empty() &&
            (!sw::parse_decimal(tuning.preset, &cpu) ||
             cpu > sw::kVpxMaxCpuUsed)) {
            err_ = "vp9 preset is cpu-used 0.." +
                   std::to_string(sw::kVpxMaxCpuUsed);
            ULOG_WARN("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_INVALID_ARG;
        }
        /* Refused values leave the session untouched: the replacement is
         * built completely (same flags as init) before the old encoder
         * is dropped. The colour_config lives in the libvpx session, so
         * it is applied to the replacement as well. */
        vpx_codec_enc_cfg_t next = enccfg_;
        if (tuning.threads > 0) next.g_threads = tuning.threads;
        if (tuning.lookahead >= 0) next.g_lag_in_frames = tuning.lookahead;
        /* P1-8: the rate-control shape is part of the request too
         * (replacement semantics: a tuning without vbv_ms goes back to
         * the profile default). */
        apply_rate_control(&next, tuning);
        const int next_cpu = cpu >= 0 ? cpu : cpu_used_;
        vpx_codec_ctx_t reopened{};
        const vpx_codec_err_t err =
            vpx_codec_enc_init(&reopened, vpx_codec_vp9_cx(), &next,
                               cfg_.bit_depth == 10
                                   ? VPX_CODEC_USE_HIGHBITDEPTH
                                   : 0);
        if (err != VPX_CODEC_OK) {
            const char* detail = vpx_codec_error_detail(&reopened);
            err_ = std::string("vpx tuning rejected by vpx_codec_enc_init: ") +
                   (detail && *detail ? detail
                                      : vpx_codec_err_to_string(err));
            vpx_codec_destroy(&reopened);
            ULOG_WARN("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_INVALID_ARG;
        }
        vpx_codec_control(&reopened, VP8E_SET_CPUUSED, next_cpu);
        if (cfg_.has_color &&
            !apply_color_controls(&reopened, color_space_, cfg_.color.range)) {
            vpx_codec_destroy(&reopened);
            return fail(nullptr, UCODEC_ERR_SW_FAILED, err_);
        }
        vpx_codec_destroy(&encoder_);
        encoder_ = reopened;
        enccfg_ = next;
        cpu_used_ = next_cpu;
        cfg_.sw_tuning = tuning;
        return UCODEC_OK;
    }

    ~VpxVp9Encoder() override { vpx_codec_destroy(&encoder_); }

    bool accepts_format(int fmt) const override {
        if (cfg_.bit_depth == 10) /* Profile 2 planar/semi-planar 16-bit */
            return fmt == UCODEC_FMT_YUV420P10 || fmt == UCODEC_FMT_P010;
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
        const vpx_img_fmt_t img_fmt = cfg_.bit_depth == 10
                                          ? VPX_IMG_FMT_I42016
                                          : VPX_IMG_FMT_I420;
        if (!vpx_img_wrap(&img, img_fmt, cfg_.width, cfg_.height, 1,
                          reinterpret_cast<unsigned char*>(1))) {
            err_ = "vpx_img_wrap failed";
            return UCODEC_ERR_SW_FAILED;
        }
        uint8_t* planes[3] = {frame->data[0], frame->data[1], frame->data[2]};
        int strides[3] = {frame->linesize[0], frame->linesize[1],
                          frame->linesize[2]};
        if (cfg_.bit_depth == 10) {
            /* libvpx high-bit-depth input is 16-bit little-endian with
             * the 10 significant bits in the LOW bits (the
             * UCODEC_FMT_YUV420P10 face; the layout FFmpeg's libvpxenc
             * feeds). P010 (VAAPI face: 10 bits in the high bits, UV
             * interleaved) is converted into a planar staging buffer. */
            if (!frame->data[1] ||
                (frame->format == UCODEC_FMT_YUV420P10 &&
                 !frame->data[2])) {
                err_ = "10-bit vpx input needs all planes";
                return UCODEC_ERR_INVALID_ARG;
            }
            if (frame->format == UCODEC_FMT_P010)
                stage_p010(frame, planes, strides);
            /* The 16-bit container carries 10 valid bits (vpx_img_wrap
             * marks I42016 as plain 16-bit; the encoder's authority is
             * enccfg_.g_input_bit_depth). */
            img.bit_depth = VPX_BITS_10;
        }
        img.planes[VPX_PLANE_Y] = planes[0];
        img.planes[VPX_PLANE_U] = planes[1];
        img.planes[VPX_PLANE_V] = planes[2];
        img.stride[VPX_PLANE_Y] = static_cast<unsigned int>(strides[0]);
        img.stride[VPX_PLANE_U] = static_cast<unsigned int>(strides[1]);
        img.stride[VPX_PLANE_V] = static_cast<unsigned int>(strides[2]);
        /* P1-1: VPX_EFLAG_FORCE_KF (vpx_encoder.h) makes this submitted
         * picture the key frame of its GOP; VP8_EFLAG_* are the decoder
         * flags and do not exist in this API surface. Consumed only
         * after libvpx accepted the picture. */
        const bool force_key = pending_keyframes_ != 0;
        const long flags = force_key ? VPX_EFLAG_FORCE_KF : 0;
        if (vpx_codec_encode(&encoder_, &img, static_cast<int64_t>(frame->pts),
                             1, flags, deadline_) != VPX_CODEC_OK) {
            err_ = std::string("vpx_codec_encode: ") + vpx_status_text(encoder_);
            ULOG_DEBUG("vpx-direct: %s", err_.c_str());
            return UCODEC_ERR_SW_FAILED;
        }
        if (force_key) --pending_keyframes_;
        return drain(cb, user);
    }

    ucodec_status flush(PacketCb cb, void* user) override {
        /* A recording session holds the lookahead/reorder tail, and
         * libvpx's EOS drains it in stages: one encode(NULL) call emits
         * the ready pictures but can leave the tail queued (measured
         * 2026-11-27: a 300-frame VP9 recording session emitted 18
         * packets on the first EOS call, 6 on the second and none on the
         * third, i.e. a single-call flush lost 6 frames). Keep calling
         * until a call yields no packet - the x264/x265 drain shape.
         * Low-latency sessions hold nothing, so their first call yields
         * nothing and the loop stops immediately. */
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

    /* P1-8: the VBV (decoder) buffer duration this session carries.
     * Low latency is CBR-shaped with a one-second buffer; recording has
     * no explicit buffer request and keeps libvpx's VBR default. */
    int vbv_ms_for(const SwTuning& t) const {
        if (t.has && t.vbv_ms >= 0) return t.vbv_ms;
        return cfg_.low_latency ? sw::kLowLatencyVbvMs : 0;
    }
    int vbv_ms() const { return vbv_ms_for(cfg_.sw_tuning); }

    /* P1-8: rate-control fields derived from the live target. libvpx
     * has native CBR (VPX_CBR) and expresses the buffer in
     * milliseconds, so the one-second model survives a P1-2 retarget
     * without recomputation. A recording session stays VPX_VBR; a
     * vbv_ms request only bounds its swing. */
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
        /* ms == 0 (recording default): rc_buf_* keep libvpx's own
         * defaults - VPX_VBR does not need an explicit buffer. */
    }
    void apply_rate_control(vpx_codec_enc_cfg_t* cfg) const {
        apply_rate_control(cfg, cfg_.sw_tuning);
    }

    /* H.273 triple -> VP9 color_space enum. Only the tuples the enum can
     * reproduce round-trip exactly; the table matches the tracker's
     * inverse mapping (src/parse/color_info.cpp). */
    static int color_space_for(const ucodec_color_info& c, std::string* why) {
        if (c.mastering_display_present || c.content_light_level_present) {
            *why = "vp9 carries no in-band HDR10 mastering/CLL metadata";
            return -1;
        }
        struct Entry {
            int primaries, transfer, matrix, color_space;
        };
        static const Entry kMap[] = {
            {2, 2, 2, 0},  /* CS_UNKNOWN: unspecified description */
            {1, 1, 1, 2},  /* CS_BT_709 */
            {5, 6, 5, 1},  /* CS_BT_601 (BT.470BG primaries/matrix) */
            {6, 6, 6, 3},  /* CS_SMPTE_170 */
            {7, 7, 7, 4},  /* CS_SMPTE_240 */
            {9, 14, 9, 5}, /* CS_BT_2020, 10-bit NCL transfer */
        };
        for (const Entry& e : kMap)
            if (e.primaries == c.primaries && e.transfer == c.transfer &&
                e.matrix == c.matrix)
                return e.color_space;
        *why = "vp9 colour_config cannot represent this colour triple";
        return -1;
    }

    bool apply_color_controls(vpx_codec_ctx_t* ctx, int color_space,
                              int range) {
        if (vpx_codec_control(ctx, VP9E_SET_COLOR_SPACE, color_space) !=
            VPX_CODEC_OK) {
            err_ = "VP9E_SET_COLOR_SPACE failed";
            return false;
        }
        if (vpx_codec_control(ctx, VP9E_SET_COLOR_RANGE, range) !=
            VPX_CODEC_OK) {
            err_ = "VP9E_SET_COLOR_RANGE failed";
            return false;
        }
        return true;
    }

    /* P010 (10 bits in the HIGH bits, UV interleaved) -> planar 16-bit
     * samples with the 10 significant bits in the LOW bits, the layout
     * libvpx's high-bit-depth encoder takes (same as
     * UCODEC_FMT_YUV420P10, which therefore passes through uncopied). */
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
            ++packets_delivered_;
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
    int color_space_ = 0;            /* P1-6 VP9 color_space enum */
    int64_t bitrate_ = 0;            /* target the live config carries */
    uint32_t pending_keyframes_ = 0; /* P1-1 forced-IDR queue */
    uint64_t packets_delivered_ = 0; /* flush loop: did EOS emit? */
    std::vector<uint8_t> p010_;      /* P010 -> planar 16-bit staging */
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
        deccfg.threads = static_cast<unsigned int>(dec_threads());
        if (vpx_codec_dec_init(&decoder_, vpx_codec_vp9_dx(), &deccfg, 0) !=
            VPX_CODEC_OK) {
            err_ = "vpx_codec_dec_init failed";
            if (reason) *reason = err_;
            return UCODEC_ERR_SW_FAILED;
        }
        return UCODEC_OK;
    }

    ~VpxVp9Decoder() override { vpx_codec_destroy(&decoder_); }

    /* P1-7: libvpx's decoder threads only parallelise tiles inside one
     * picture, so every count yields the same frames at the same call
     * (1/2/4/8/16 threads hash identically and deliver the first frame
     * in the call that fed it, measured 2026-11-27 on 2/4/8-tile
     * 720p/1080p/4K streams). */
    bool supports_threads() const override { return true; }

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
    /* P1-7: the session budget (ucodec_decoder_set_threads) replaces
     * the wrapper's thread resolution; 0 keeps it. libvpx clamps the
     * count itself to what the stream's tiles can use. */
    int dec_threads() const {
        return cfg_.threads > 0 ? cfg_.threads : vpx_threads();
    }

    ucodec_status feed_and_drain(const uint8_t* data, unsigned int size,
                                 const FrameCb& cb) {
        if (vpx_codec_decode(&decoder_, data, size, nullptr, 0) !=
            VPX_CODEC_OK) {
            err_ = std::string("vpx_codec_decode: ") +
                   vpx_status_text(decoder_);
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
