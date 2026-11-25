// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVENC/NVDEC path tests. All tests skip when the GPU or build does not
 * provide NVENC (probe bit 0), so the suite is green on VAAPI-only and
 * software-only machines and meaningful on NVIDIA hardware. */
#include "test_util.h"

#include <gtest/gtest.h>

#include <algorithm>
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

/* P1-1: force one IDR on the next submission through the public API.
 * Low-latency (bf=0) sessions deliver in submission order, so the
 * requested frame's packet is the IDR and dts == pts stays intact. */
TEST(Nvenc, KeyframeRequestLowLatency) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    ucodec_enc_config c = enc_cfg("h264");
    c.allow_sw_fallback = 0; /* demand the NVENC leg */
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < 5; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_request_keyframe(e));
    for (int i = 5; i < 8; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    /* Exactly the requested frame is key after warmup. */
    int keys = 0;
    for (const auto& p : sink.packets) {
        if (p.pts < 5) continue;
        keys += p.key;
        if (p.key) {
            EXPECT_EQ(5, p.pts);
        }
    }
    EXPECT_EQ(1, keys);
    /* bf=0: dts == pts and the IDR is the next delivered packet. */
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);
    for (size_t i = 0; i < sink.packets.size(); ++i) {
        if (sink.packets[i].pts != 5) continue;
        EXPECT_EQ(1, sink.packets[i].key);
        ASSERT_GT(sink.packets.size(), i + 1);
        EXPECT_FALSE(sink.packets[i + 1].key);
    }

    /* The mid-stream IDR decodes: SW round trip, all eight pictures. */
    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : sink.packets)
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, p.bytes.data(),
                                                   (int)p.bytes.size(), p.pts));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);
    ASSERT_EQ(8u, fs.frames.size());
}

/* P1-1 on a recording session (H.264 bf=3): the forced IDR is the
 * requested picture's packet; the submission-order dts FIFO stays
 * monotonic and the reorder window keeps presenting every frame. */
TEST(Nvenc, KeyframeRequestRecording) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    ucodec_enc_config c = enc_cfg("h264");
    c.low_latency = 0; /* recording shape: B-frames allowed */
    c.allow_sw_fallback = 0;
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < 10; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_request_keyframe(e));
    for (int i = 10; i < 20; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    std::vector<int64_t> key_pts;
    for (const auto& p : sink.packets)
        if (p.key) key_pts.push_back(p.pts);
    ASSERT_EQ(2u, key_pts.size()); /* frame 0 + the request */
    EXPECT_EQ(0, key_pts[0]);
    EXPECT_EQ(10, key_pts[1]);
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
    std::vector<int64_t> pts;
    for (const auto& p : sink.packets) pts.push_back(p.pts);
    std::sort(pts.begin(), pts.end());
    ASSERT_EQ(20u, pts.size());
    for (int64_t i = 0; i < 20; ++i)
        ASSERT_EQ(i, pts[static_cast<size_t>(i)]);
}

/* P1-2: nvEncReconfigureEncoder retargets rate control in place. The
 * window must follow the target, no frame may be lost, the submission
 * FIFO keeps dts monotonic (LL: dts == pts) and the encoder must not
 * force an IDR (forceIDR=0). */
TEST(Nvenc, BitrateReconfigureLowLatency) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    ucodec_enc_config c = enc_cfg("h264");
    c.bitrate = 200000;
    c.allow_sw_fallback = 0; /* demand the NVENC leg */
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    constexpr int kWindow = 20, kChange = 2 * kWindow;
    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < kChange; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 4000000));
    EXPECT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));
    for (int i = kChange; i < kChange + kWindow; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    long long low = 0, high = 0;
    std::vector<int64_t> key_pts;
    for (const auto& p : sink.packets) {
        if (p.pts >= kWindow && p.pts < kChange)
            low += static_cast<long long>(p.bytes.size());
        if (p.pts >= kChange) high += static_cast<long long>(p.bytes.size());
        if (p.key) key_pts.push_back(p.pts);
    }
    EXPECT_GT(low, 0);
    EXPECT_GT(high, low * 2)
        << "window did not follow the target: low=" << low
        << " high=" << high;
    ASSERT_EQ(static_cast<size_t>(kChange + kWindow), sink.packets.size());
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);
    /* forceIDR=0: only the session's first picture is key. */
    ASSERT_EQ(1u, key_pts.size());
    EXPECT_EQ(0, key_pts[0]);

    /* The retargeted stream still decodes end to end (SW reference). */
    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : sink.packets)
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, p.bytes.data(),
                                                   (int)p.bytes.size(), p.pts));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);
    ASSERT_EQ(static_cast<size_t>(kChange + kWindow), fs.frames.size());
}

/* P1-2 on the recording shape (h264 bf=3): the reconfigure must keep
 * the reorder pipeline intact - every picture presented once, dts
 * strictly monotonic, no extra key picture. */
TEST(Nvenc, BitrateReconfigureRecording) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    ucodec_enc_config c = enc_cfg("h264");
    c.bitrate = 2000000;
    c.low_latency = 0;
    c.allow_sw_fallback = 0;
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < 10; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 4000000));
    for (int i = 10; i < 20; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    ASSERT_EQ(20u, sink.packets.size());
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
    std::vector<int64_t> pts;
    std::vector<int64_t> key_pts;
    for (const auto& p : sink.packets) {
        pts.push_back(p.pts);
        if (p.key) key_pts.push_back(p.pts);
    }
    std::sort(pts.begin(), pts.end());
    for (int64_t i = 0; i < 20; ++i)
        ASSERT_EQ(i, pts[static_cast<size_t>(i)]);
    ASSERT_EQ(1u, key_pts.size());
    EXPECT_EQ(0, key_pts[0]);

    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : sink.packets)
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, p.bytes.data(),
                                                   (int)p.bytes.size(), p.pts));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);
    ASSERT_EQ(20u, fs.frames.size());
}
