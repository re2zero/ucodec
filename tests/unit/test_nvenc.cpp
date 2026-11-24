// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVENC/NVDEC path tests. All tests skip when the GPU or build does not
 * provide NVENC (probe bit 0), so the suite is green on VAAPI-only and
 * software-only machines and meaningful on NVIDIA hardware. */
#include "test_util.h"

#include <gtest/gtest.h>

#include <vector>

using namespace ucodec_test;

namespace {

bool nvenc_available() {
    ucodec_probe_result r;
    if (ucodec_probe(&r) != UCODEC_OK) return false;
    return r.has_nvenc != 0;
}

/* Matrix row lookup by canonical name (rows always exist). */
const ucodec_codec_caps* caps_for(const ucodec_probe_result& r,
                                  const char* codec) {
    for (int i = 0; i < r.n_codec_caps; ++i)
        if (std::strcmp(r.codec_caps[i].codec, codec) == 0)
            return &r.codec_caps[i];
    return nullptr;
}

ucodec_enc_config enc_cfg(const char* codec) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = 1;
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    return c;
}

/* Encode N synthetic frames with the given config, return packets.
 * (EXPECT-based: ASSERT_* is void-return only.) */
std::vector<Packet> encode_n(const ucodec_enc_config& cfg, int n,
                             ucodec_path* path_out, std::string* reason_out) {
    std::vector<Packet> out;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&cfg, &e) != UCODEC_OK) {
        ADD_FAILURE() << "encoder create failed";
        return out;
    }
    if (path_out) *path_out = ucodec_encoder_get_path(e);
    if (reason_out) *reason_out = ucodec_encoder_get_path_reason(e);
    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(cfg.width, cfg.height);
    for (int i = 0; i < n; ++i) {
        yuv.fill(i);
        if (ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb, &sink) !=
            UCODEC_OK) {
            ADD_FAILURE() << "encode_ram failed at frame " << i;
            break;
        }
    }
    ucodec_encoder_flush(e, PacketSink::cb, &sink);
    ucodec_encoder_destroy(e);
    out = std::move(sink.packets);
    return out;
}

} // namespace

TEST(Nvenc, ProbeBitsAndReason) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    EXPECT_EQ(1, r.has_nvenc);
    EXPECT_NE(nullptr, ucodec_probe_last_reason());
    EXPECT_NE(nullptr, strstr(ucodec_probe_last_reason(), "nvenc-enc-h264=ok"));
}

TEST(Nvenc, H264RoundtripNvencToNvdec) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);

    ucodec_path path = UCODEC_PATH_SW;
    std::string reason;
    auto packets = encode_n(enc_cfg("h264"), 30, &path, &reason);
    if (r.has_vaapi && h264->vaapi_enc) {
        /* VAAPI wins by priority on hybrid machines */
        ASSERT_EQ(UCODEC_PATH_VAAPI, path) << reason;
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";
    }
    ASSERT_EQ(UCODEC_PATH_NVENC, path) << reason;
    EXPECT_NE(std::string::npos, reason.find("nvenc-ok"));
    ASSERT_GE(packets.size(), 30u);
    EXPECT_TRUE(has_startcode(packets.front().bytes.data(),
                              packets.front().bytes.size()));

    if (!h264->nvdec) UC_SKIP_NO_HW("nv", "no NVDEC for roundtrip");
    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 1;
    dc.allow_sw_fallback = 0; /* demand NVDEC: path assert below */
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    /* VAAPI has priority on hybrid machines; only demand NVDEC without it */
    if (ucodec_decoder_get_path(d) == UCODEC_PATH_VAAPI) {
        ucodec_decoder_destroy(d);
        GTEST_SKIP() << "VAAPI takes priority over NVDEC here";
    }
    EXPECT_EQ(UCODEC_PATH_NVDEC, ucodec_decoder_get_path(d));
    FrameSink sink;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &sink);
    for (const auto& p : packets) {
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, p.bytes.data(),
                                                   (int)p.bytes.size(), p.pts));
    }
    ucodec_decoder_flush(d);
    ucodec_decoder_destroy(d);
    ASSERT_GE(sink.frames.size(), 30u);
    EXPECT_EQ(320, sink.frames[0].width);
    EXPECT_EQ(240, sink.frames[0].height);
    EXPECT_EQ(UCODEC_FMT_NV12, sink.frames[0].format);
}

TEST(Nvenc, HevcEncodesValidStream) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* hevc = caps_for(r, "hevc");
    ASSERT_NE(nullptr, hevc);
    if (r.has_vaapi && hevc->vaapi_enc) {
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";
    }

    ucodec_path path = UCODEC_PATH_SW;
    std::string reason;
    auto packets = encode_n(enc_cfg("hevc"), 10, &path, &reason);
    /* Per-codec gate: hevc nvenc either passed its probe trial (session
     * must be NVENC) or did not (chain skips the hop with a trial
     * reason). A probed-on but failing open still leaves the historic
     * create-failure trace - both shapes keep the trail honest. */
    if (path != UCODEC_PATH_NVENC) {
        EXPECT_EQ(UCODEC_PATH_SW, path);
        EXPECT_TRUE(reason.find("nvenc hevc encode not supported (trial)") !=
                        std::string::npos ||
                    reason.find("nvenc session create failed") !=
                        std::string::npos)
            << reason;
        UC_SKIP_NO_HW("nv", "GPU lacks HEVC NVENC (recorded in path_reason)");
    }
    ASSERT_GE(packets.size(), 10u);
    EXPECT_TRUE(has_startcode(packets.front().bytes.data(),
                              packets.front().bytes.size()));

    /* decode with software to prove the bitstream is valid */
    ucodec_dec_config dc{};
    dc.codec = "hevc";
    dc.prefer_hw = 0;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    FrameSink sink;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &sink);
    for (const auto& p : packets) {
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, p.bytes.data(),
                                                   (int)p.bytes.size(), p.pts));
    }
    ucodec_decoder_flush(d);
    ucodec_decoder_destroy(d);
    EXPECT_GE(sink.frames.size(), 10u);
}

TEST(Nvenc, DeniedSwStillAllowsNvenc) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc) {
        GTEST_SKIP() << "hybrid machine: VAAPI answers before denial matters";
    }
    /* allow_sw_fallback=0 blocks only the SW hop; hw-to-hw failover is
     * inside prefer_hw, so NVENC must still satisfy the request. */
    ucodec_enc_config c = enc_cfg("h264");
    c.allow_sw_fallback = 0;
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    EXPECT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));
    ucodec_encoder_destroy(e);
}

TEST(Nvenc, PtsOrderPreserved) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc) {
        GTEST_SKIP() << "VAAPI path covered by encoder_ram tests";
    }
    ucodec_path path = UCODEC_PATH_SW;
    std::string reason;
    auto packets = encode_n(enc_cfg("h264"), 20, &path, &reason);
    ASSERT_EQ(UCODEC_PATH_NVENC, path) << reason;
    ASSERT_GE(packets.size(), 20u);
    /* delay=0 + max_b_frames=0: packets emerge in send order */
    for (size_t i = 1; i < packets.size(); ++i) {
        EXPECT_GT(packets[i].pts, packets[i - 1].pts)
            << "packet pts must be strictly increasing (" << i << ")";
    }
}
