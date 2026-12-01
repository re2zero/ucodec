// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public API boundary: NULL pointers, bad configs, use-after-destroy.
 * Everything must return UCODEC_ERR_INVALID_ARG - never segfault. */
#include "test_util.h"

#include "decode/decoder_impl.h"
#include "encode/encoder_impl.h"
#include "hw/va/bitwriter.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <string>
#include <thread>
#include <vector>

using namespace ucodec_test;

namespace {

ucodec_enc_config good_enc() {
    ucodec_enc_config c{};
    c.codec = "h264";
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 1000000;
    c.low_latency = 1;
    c.prefer_hw = 0; /* keep the suite deterministic on any machine */
    c.allow_sw_fallback = 1;
    return c;
}

ucodec_dec_config good_dec() {
    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 8;
    c.output = UCODEC_OUTPUT_RAM;
    return c;
}

/* ---- synthetic parameter sets for the P2-3 stream-shape guard ---- */

using ucodec::va::BitWriter;
using ucodec::va::rbsp_to_ebsp;

std::vector<uint8_t> annexb(const std::vector<uint8_t>& ebsp) {
    std::vector<uint8_t> out = {0x00, 0x00, 0x00, 0x01};
    out.insert(out.end(), ebsp.begin(), ebsp.end());
    return out;
}

/* High-profile H.264 SPS with no VUI, cropped to the MB grid. */
std::vector<uint8_t> h264_sps_nal(int mb_w, int mb_h) {
    BitWriter w;
    w.u1(0); w.u(3, 2); w.u(7, 5); /* forbidden, nal_ref_idc=3, type 7 */
    w.u(100, 8);                   /* High */
    w.u1(0); w.u1(0); w.u1(0);
    w.u1(1); w.u1(1);              /* constraint_set4 / 5 */
    w.u1(0); w.u1(0); w.u1(0);
    w.u(30, 8);
    w.ue(0);                       /* sps_id */
    w.ue(1);                       /* chroma_format_idc = 4:2:0 */
    w.ue(0); w.ue(0);              /* bit depths */
    w.u1(0);                       /* qpprime */
    w.u1(0);                       /* seq scaling */
    w.ue(0);                       /* log2_max_frame_num_minus4 */
    w.ue(0);                       /* poc_type */
    w.ue(0);                       /* log2_max_poc_lsb_minus4 */
    w.ue(1);                       /* max_num_ref_frames */
    w.u1(1);                       /* gaps allowed */
    w.ue(static_cast<uint32_t>(mb_w - 1));
    w.ue(static_cast<uint32_t>(mb_h - 1));
    w.u1(1);                       /* frame_mbs_only */
    w.u1(1);                       /* direct_8x8 */
    w.u1(0);                       /* crop */
    w.u1(0);                       /* vui absent */
    w.rbsp_trailing();
    return annexb(rbsp_to_ebsp(w.bits()));
}

void hevc_nal_header(BitWriter& w, int nal_type) {
    w.u(0, 1);
    w.u(static_cast<uint32_t>(nal_type), 6);
    w.u(0, 6);
    w.u(1, 3);
}

/* Main-profile PTL: the same shape test_va_hevc_host writes. */
void hevc_ptl(BitWriter& w) {
    w.u(0, 2);   /* profile_space */
    w.u1(0);     /* tier */
    w.u(1, 5);   /* profile_idc = Main */
    w.u(0, 1);
    w.u1(1);
    w.u(0, 30);
    w.u1(1); w.u1(0); w.u1(0); w.u1(0);
    w.u(0, 43);
    w.u1(0);
    w.u(120, 8);
}

std::vector<uint8_t> hevc_vps_nal() {
    BitWriter w;
    hevc_nal_header(w, 32); /* VPS */
    w.u(0, 4);
    w.u(3, 2);
    w.u(0, 6);
    w.u(0, 3);
    w.u1(1);
    w.u(0xffff, 16);
    hevc_ptl(w);
    w.u1(1);
    w.ue(3);
    w.ue(0);
    w.ue(0);
    w.u(0, 6);
    w.ue(0);
    w.u1(0);
    w.u1(0);
    w.rbsp_trailing();
    return annexb(rbsp_to_ebsp(w.bits()));
}

/* Main-profile 8-bit 4:2:0 SPS (one empty ST-RPS, no VUI). */
std::vector<uint8_t> hevc_sps_nal(int w_luma, int h_luma) {
    BitWriter w;
    hevc_nal_header(w, 33); /* SPS */
    w.u(0, 4);              /* vps_id */
    w.u(0, 3);              /* max_sub_layers_minus1 */
    w.u1(1);                /* temporal_id_nesting */
    hevc_ptl(w);
    w.ue(0);                /* sps_id */
    w.ue(1);                /* chroma_format_idc */
    w.ue(static_cast<uint32_t>(w_luma));
    w.ue(static_cast<uint32_t>(h_luma));
    w.u1(0);                /* conformance_window */
    w.ue(0);                /* bit_depth_luma_minus8 */
    w.ue(0);                /* bit_depth_chroma_minus8 */
    w.ue(0);                /* log2_max_poc_lsb_minus4 */
    w.u1(1);                /* sub_layer_ordering_info_present */
    w.ue(5);                /* max_dec_pic_buffering_minus1 */
    w.ue(0);                /* num_reorder_pics */
    w.ue(0);                /* max_latency */
    w.ue(0);                /* log2_min_cb_minus3 */
    w.ue(1);                /* log2_diff_max_min_cb */
    w.ue(0);                /* log2_min_tb_minus2 */
    w.ue(2);                /* log2_diff_max_min_tb */
    w.ue(0);                /* max_transform_hierarchy_depth_inter */
    w.ue(0);                /* max_transform_hierarchy_depth_intra */
    w.u1(0);                /* scaling_list_enabled */
    w.u1(0);                /* amp_enabled */
    w.u1(0);                /* sao_enabled */
    w.u1(0);                /* pcm_enabled */
    w.ue(1);                /* nb_st_rps */
    w.ue(0);                /* num_negative_pics */
    w.ue(0);                /* num_positive_pics */
    w.u1(0);                /* long_term_ref_pics_present */
    w.u1(0);                /* sps_temporal_mvp_enabled */
    w.u1(0);                /* strong_intra_smoothing */
    w.u1(0);                /* vui absent */
    w.u1(0);                /* sps_extension_present */
    w.rbsp_trailing();
    return annexb(rbsp_to_ebsp(w.bits()));
}

} // namespace

/* ---------------- create validation ---------------- */

TEST(ApiBoundary, EncoderCreateNullArgs) {
    ucodec_encoder* e = nullptr;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(nullptr, &e));
    ucodec_enc_config c = good_enc();
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, nullptr));
}

TEST(ApiBoundary, EncoderCreateBadConfig) {
    ucodec_encoder* e = nullptr;
    ucodec_enc_config c = good_enc();

    c.codec = nullptr;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc(); c.codec = "gif";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc(); c.width = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc(); c.height = -10;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc(); c.fps = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc(); c.bitrate = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc(); c.width = 99999;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    /* P1-5: the bit depth selects the input face; values outside
     * 0/8/10 have no session shape. */
    c = good_enc(); c.bit_depth = 12;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc(); c.bit_depth = -8;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
}

TEST(ApiBoundary, DecoderCreateNullAndBad) {
    ucodec_decoder* d = nullptr;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(nullptr, &d));
    ucodec_dec_config c = good_dec();
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, nullptr));

    /* A plausible name the codec table deliberately does not carry
     * ("vp8" became a real row in the codec-matrix batch). */
    c.codec = "theora";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
    c = good_dec(); c.codec = nullptr;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
    /* DMABUF output without the hw path is a config error (S3); with hw
     * enabled the create outcome is machine-dependent (test_dmabuf). */
    c = good_dec(); c.output = UCODEC_OUTPUT_DMABUF; c.prefer_hw = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));

    /* P2-3: output is a closed enum - out-of-range values used to pass
     * validation and behave like RAM. */
    c = good_dec(); c.output = static_cast<ucodec_output>(2);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
    c = good_dec(); c.output = static_cast<ucodec_output>(-1);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));

    /* P2-3: extradata size/pointer pair must be coherent before any
     * length-prefixed converter walks it. */
    c = good_dec();
    c.extradata = nullptr;
    c.extradata_size = 16;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
    c = good_dec();
    c.extradata_size = -1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
}

TEST(ApiBoundary, StatusStrNamesEveryValue) {
    EXPECT_STREQ("ok", ucodec_status_str(UCODEC_OK));
    EXPECT_STREQ("invalid-arg", ucodec_status_str(UCODEC_ERR_INVALID_ARG));
    EXPECT_STREQ("no-device", ucodec_status_str(UCODEC_ERR_NO_DEVICE));
    EXPECT_STREQ("unsupported", ucodec_status_str(UCODEC_ERR_UNSUPPORTED));
    EXPECT_STREQ("hw-failed", ucodec_status_str(UCODEC_ERR_HW_FAILED));
    EXPECT_STREQ("sw-failed", ucodec_status_str(UCODEC_ERR_SW_FAILED));
    EXPECT_STREQ("dmabuf-failed", ucodec_status_str(UCODEC_ERR_DMABUF));
    EXPECT_STREQ("internal", ucodec_status_str(UCODEC_ERR_INTERNAL));
    EXPECT_STREQ("unknown", ucodec_status_str(static_cast<ucodec_status>(99)));
    EXPECT_NE(nullptr, ucodec_status_str(static_cast<ucodec_status>(-1)));
}

/* P2-3 shape guard: an SPS above UCODEC_MAX_DIMENSION is refused by the
 * public layer with UNSUPPORTED. The packet never reaches an engine, so
 * the test needs no hardware and no decodable picture. */
TEST(ApiBoundary, OversizedSpsRejectedAtDecode) {
    struct Case {
        const char* codec;
        std::vector<uint8_t> packet;
    };
    /* h264: 513 MBs = 8208 luma samples, one over the 8192 limit.
     * hevc: the same one-over width in luma samples. */
    std::vector<Case> cases;
    cases.push_back({"h264", h264_sps_nal(513, 240)});
    {
        std::vector<uint8_t> vps = hevc_vps_nal();
        std::vector<uint8_t> sps = hevc_sps_nal(UCODEC_MAX_DIMENSION + 8, 240);
        std::vector<uint8_t> both = vps;
        both.insert(both.end(), sps.begin(), sps.end());
        cases.push_back({"hevc", both});
    }

    for (const Case& tc : cases) {
        ucodec_dec_config c = good_dec();
        c.codec = tc.codec;
        ucodec_decoder* d = nullptr;
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d)) << tc.codec;
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
                  ucodec_decoder_decode(d, tc.packet.data(),
                                        static_cast<int>(tc.packet.size()), 0))
            << tc.codec;
        const char* reason = ucodec_decoder_get_path_reason(d);
        ASSERT_NE(nullptr, reason);
        EXPECT_NE(std::string::npos, std::string(reason).find("limit 8192"))
            << tc.codec << ": " << reason;
        /* Flush stays callable after the refusal. */
        EXPECT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
        ucodec_decoder_destroy(d);
    }
}

/* The same SPS in avcC/hvcC position is a create-time refusal: the
 * length-prefixed converter accepts Annex-B extradata, and the shape
 * guard sees the declared size before an engine exists. */
TEST(ApiBoundary, OversizedSpsRejectedAtCreate) {
    std::vector<uint8_t> h264 = h264_sps_nal(513, 240);
    ucodec_decoder* d = nullptr;
    ucodec_dec_config c = good_dec();
    c.codec = "h264";
    c.packet_format = UCODEC_PKTS_LENGTH_PREFIXED;
    c.extradata = h264.data();
    c.extradata_size = static_cast<int>(h264.size());
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, ucodec_decoder_create(&c, &d));

    std::vector<uint8_t> vps = hevc_vps_nal();
    std::vector<uint8_t> sps = hevc_sps_nal(UCODEC_MAX_DIMENSION + 8, 240);
    std::vector<uint8_t> hvc = vps;
    hvc.insert(hvc.end(), sps.begin(), sps.end());
    c = good_dec();
    c.codec = "hevc";
    c.packet_format = UCODEC_PKTS_LENGTH_PREFIXED;
    c.extradata = hvc.data();
    c.extradata_size = static_cast<int>(hvc.size());
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, ucodec_decoder_create(&c, &d));
}

TEST(ApiBoundary, EncoderDimensionLimitIsExact) {
    ucodec_encoder* e = nullptr;
    ucodec_enc_config c = good_enc();
    c.width = UCODEC_MAX_DIMENSION + 1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
    c = good_enc();
    c.height = UCODEC_MAX_DIMENSION + 1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
}

/* ---------------- NULL handle / garbage handle ---------------- */

TEST(ApiBoundary, NullHandles) {
    ucodec_frame f{};
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(nullptr, &f, PacketSink::cb, nullptr));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_flush(nullptr, PacketSink::cb, nullptr));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(nullptr));
    EXPECT_STREQ("invalid handle", ucodec_encoder_get_path_reason(nullptr));
    ucodec_encoder_destroy(nullptr); /* no crash */

    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_decode(nullptr, nullptr, 0, 0));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_flush(nullptr));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(nullptr));
    EXPECT_STREQ("invalid handle", ucodec_decoder_get_path_reason(nullptr));
    ucodec_decoder_destroy(nullptr); /* no crash */

    /* set_cb with NULL handle must not crash */
    ucodec_decoder_set_ram_cb(nullptr, nullptr, nullptr);
    ucodec_decoder_set_dmabuf_cb(nullptr, nullptr, nullptr);
}

TEST(ApiBoundary, GarbageHandle) {
    /* pointers never created by the library */
    int dummy = 0;
    ucodec_encoder* bogus_enc = reinterpret_cast<ucodec_encoder*>(&dummy);
    ucodec_decoder* bogus_dec = reinterpret_cast<ucodec_decoder*>(&dummy);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(bogus_enc, nullptr, PacketSink::cb,
                                        nullptr));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_decode(bogus_dec, nullptr, 0, 0));
}

/* The internal engine interface's default request_keyframe() is the
 * honest "no knob" answer (P1-1). Every shipped engine overrides it, so
 * this pins the contract that future engine slots inherit. */
namespace {
class StubEncoderImpl final : public ucodec::IEncoderImpl {
public:
    ucodec_status encode_ram(const ucodec_frame*, ucodec::PacketCb,
                             void*) override {
        return UCODEC_OK;
    }
    ucodec_status flush(ucodec::PacketCb, void*) override {
        return UCODEC_OK;
    }
    bool accepts_format(int) const override { return false; }
    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "stub"; }
    const std::string& last_error() const override { return err_; }

private:
    std::string err_;
};
} // namespace

TEST(ApiBoundary, EncoderImplDefaultKeyframeRequestIsUnsupported) {
    StubEncoderImpl impl;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, impl.request_keyframe());
}

TEST(ApiBoundary, EncoderImplDefaultSetBitrateIsUnsupported) {
    StubEncoderImpl impl;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, impl.set_bitrate(800000));
}

/* P1-7: the same inherited contract for the per-session thread knobs. A
 * future engine slot that implements neither answers UNSUPPORTED, never
 * a silent no-op. */
TEST(ApiBoundary, EncoderImplDefaultSwTuningIsUnsupported) {
    StubEncoderImpl impl;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              impl.set_sw_tuning(ucodec::SwTuning{}));
}

namespace {
class StubDecoderImpl final : public ucodec::IDecoderImpl {
public:
    ucodec_status decode(const uint8_t*, int, int64_t,
                         const ucodec::FrameCb&) override {
        return UCODEC_OK;
    }
    ucodec_status flush(const ucodec::FrameCb&) override {
        return UCODEC_OK;
    }
    ucodec_path path() const override { return UCODEC_PATH_SW; }
    const char* engine_id() const override { return "stub"; }
    const std::string& last_error() const override { return err_; }

private:
    std::string err_;
};
} // namespace

TEST(ApiBoundary, DecoderImplDefaultThreadKnobIsUnsupported) {
    StubDecoderImpl impl;
    EXPECT_FALSE(impl.supports_threads());
}

TEST(ApiBoundary, DecoderSetThreadsHandleAndRangeChecks) {
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(nullptr, 2));

    ucodec_dec_config c = good_dec();
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ASSERT_NE(nullptr, d);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(d, -1));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(d, 257));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_set_threads(d, INT32_MAX));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(d, -256));
    /* good_dec() is an h264 session (OpenH264): the range is checked
     * first, then the engine answers for its missing knob - also for the
     * "keep the default" value. */
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, ucodec_decoder_set_threads(d, 0));
    ucodec_decoder_destroy(d);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(d, 2));
}

TEST(ApiBoundary, EncoderSetBitrateHandleAndRangeChecks) {
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_bitrate(nullptr, 800000));
    int dummy = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_bitrate(
                  reinterpret_cast<ucodec_encoder*>(&dummy), 800000));

    ucodec_enc_config c = good_enc();
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    /* Range: positive and inside int32 (every engine field is int or
     * uint32 bits/s / kbit/s). */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_bitrate(e, 0));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_bitrate(e, -1));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_bitrate(e, 2147483648LL));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_bitrate(e, INT64_MAX));
    /* In range: accepted, and setting the same target twice is a no-op. */
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 4000000));
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 4000000));
    ucodec_encoder_destroy(e);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_bitrate(e, 4000000));
}

TEST(ApiBoundary, EncoderRequestKeyframeHandleChecks) {
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_request_keyframe(nullptr));
    int dummy = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_request_keyframe(
                                          reinterpret_cast<ucodec_encoder*>(
                                              &dummy)));

    /* A live session answers OK (every shipped engine implements the
     * knob); once destroyed the handle is invalid again. */
    ucodec_enc_config c = good_enc();
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_request_keyframe(e));
    ucodec_encoder_destroy(e);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_request_keyframe(e));
}

/* ---------------- use-after-destroy ---------------- */

TEST(ApiBoundary, UseAfterDestroyEncoder) {
    ucodec_enc_config c = good_enc();
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    ucodec_encoder_destroy(e);

    ucodec_frame f{};
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &f, PacketSink::cb, nullptr));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_flush(e, PacketSink::cb, nullptr));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_dmabuf(e, nullptr, PacketSink::cb, nullptr));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    ucodec_encoder_destroy(e); /* double destroy must be a safe no-op */
}

TEST(ApiBoundary, UseAfterDestroyDecoder) {
    ucodec_dec_config c = good_dec();
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ucodec_decoder_destroy(d);

    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_decode(d, testvec::h264_annexb, 100, 0));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_flush(d));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
    ucodec_decoder_destroy(d); /* double destroy */
}

/* ---------------- zero-frame flush (SVT-AV1 EOS hang) ---------------- */

/* A fresh encoder must be flushable without ever submitting a frame.
 * SVT-AV1 1.7 blocks forever on the EOS path in that shape, so the
 * engine answers the empty flush itself. The call runs on a watchdog
 * thread: a regression fails this leg instead of wedging the binary. */
TEST(ApiBoundary, EncoderZeroFrameFlushDoesNotBlock) {
    ucodec_enc_config c = good_enc();
    c.codec = "av1";
    c.width = 320;
    c.height = 240;
    c.bitrate = 800000;
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    /* Static sink: if the flush regresses the detached thread must not
     * write into a dead stack frame while later tests run. */
    static ucodec_test::PacketSink sink;

    std::atomic<bool> done{false};
    ucodec_status st = UCODEC_ERR_INTERNAL;
    std::thread runner([&] {
        st = ucodec_encoder_flush(e, PacketSink::cb, &sink);
        done.store(true);
    });
    for (int i = 0; i < 200 && !done.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!done.load()) {
        runner.detach(); /* process exit reaps the stuck thread */
        ADD_FAILURE() << "zero-frame flush blocked for 10 s (SVT EOS hang)";
        /* Deliberately leak `e`: destroying a blocked encoder would
         * wedge the test in the same place. */
        return;
    }
    runner.join();
    EXPECT_EQ(UCODEC_OK, st);
    EXPECT_TRUE(sink.packets.empty())
        << "an empty session cannot produce packets";
    ucodec_encoder_destroy(e);
}

/* Flushing an empty session must leave it usable: a later encode+flush
 * pair still yields the stream (the fast path must not consume EOS). */
TEST(ApiBoundary, EncoderFlushBeforeUseKeepsSessionUsable) {
    ucodec_enc_config c = good_enc();
    c.codec = "av1";
    c.width = 320;
    c.height = 240;
    c.bitrate = 800000;
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    EXPECT_TRUE(sink.packets.empty());

    ucodec_test::YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    yuv.sync(0);
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb, &sink));
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    EXPECT_FALSE(sink.packets.empty())
        << "a flushed-empty session must still encode afterwards";
    ucodec_encoder_destroy(e);
}

/* ---------------- live handle, bad per-call args ---------------- */

TEST(ApiBoundary, EncoderEncodeBadArgs) {
    ucodec_enc_config c = good_enc();
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));

    /* NULL frame, NULL callback */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, nullptr, PacketSink::cb, nullptr));
    ucodec_frame f{};
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &f, nullptr, nullptr));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_flush(e, nullptr, nullptr));

    /* frame with NULL data */
    f.width = 320; f.height = 240; f.format = UCODEC_FMT_YUV420P;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &f, PacketSink::cb, nullptr));

    /* mismatched size */
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    yuv.sync(0);
    f = yuv.frame;
    f.width = 640; f.height = 480;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &f, PacketSink::cb, nullptr));

    /* unsupported format */
    f = yuv.frame;
    f.format = UCODEC_FMT_BGRA;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &f, PacketSink::cb, nullptr));

    /* Depth is a session contract: this 8-bit session rejects the 10-bit
     * faces (P010 / YUV420P10) at the boundary instead of truncating.
     * The accepting side (bit_depth=10 sessions) lives in
     * test_encoder_ram.cpp's TenBit cases. */
    std::vector<uint8_t> ten_bit(320 * 240 * 3);
    f = yuv.frame;
    f.data[0] = ten_bit.data();
    f.data[1] = ten_bit.data() + 320 * 240;
    f.data[2] = nullptr;
    f.linesize[0] = 320 * 2;
    f.linesize[1] = 320 * 2;
    f.linesize[2] = 0;
    f.format = UCODEC_FMT_P010;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &f, PacketSink::cb, nullptr));
    f.format = UCODEC_FMT_YUV420P10;
    f.data[2] = ten_bit.data() + 320 * 240 + 160 * 120 * 2;
    f.linesize[1] = 320;
    f.linesize[2] = 320;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &f, PacketSink::cb, nullptr));

    /* dmabuf: S4 stub */
    ucodec_dmabuf_frame df{};
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_encode_dmabuf(e, &df, PacketSink::cb, nullptr));

    ucodec_encoder_destroy(e);
}

TEST(ApiBoundary, DecoderDecodeBadArgs) {
    ucodec_dec_config c = good_dec();
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));

    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_decode(d, nullptr, 10, 0));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_decode(d, testvec::h264_annexb, 0, 0));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_decode(d, testvec::h264_annexb, -5, 0));

    ucodec_decoder_destroy(d);
}

/* ---------------- format plane count utility ---------------- */

TEST(ApiBoundary, FormatPlaneCount) {
    EXPECT_EQ(3, ucodec_format_plane_count(UCODEC_FMT_YUV420P));
    /* Header contract (ucodec.h): 1 packed, 2 NV12, 3 YUV420. The
     * historic value was 3 for NV12 - callers iterating it would read
     * past the real planes of a semi-planar frame. */
    EXPECT_EQ(2, ucodec_format_plane_count(UCODEC_FMT_NV12));
    EXPECT_EQ(1, ucodec_format_plane_count(UCODEC_FMT_BGRA));
    /* E5d 10-bit faces: P010 is semi-planar (Y + interleaved UV, the
     * VAAPI delivery), YUV420P10 planar (the software decoder output) */
    EXPECT_EQ(2, ucodec_format_plane_count(UCODEC_FMT_P010));
    EXPECT_EQ(3, ucodec_format_plane_count(UCODEC_FMT_YUV420P10));
    EXPECT_EQ(0, ucodec_format_plane_count(UCODEC_FMT_NONE));
    EXPECT_EQ(0, ucodec_format_plane_count(987654));
}
