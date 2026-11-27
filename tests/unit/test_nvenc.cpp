// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVENC/NVDEC path tests. All tests skip when the GPU or build does not
 * provide NVENC (probe bit 0), so the suite is green on VAAPI-only and
 * software-only machines and meaningful on NVIDIA hardware. */
#include "test_util.h"

#include "parse/bitreader.h"
#include "parse/color_info.h"
#include "parse/hevc_ps.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <set>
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

/* ---------------- P1-3: runtime fallback on NVENC sessions -------------
 *
 * UCODEC_INJECT_ENCODE_HW_FAIL makes the next submission answer
 * HW_FAILED before the impl runs (a hw session breaking mid-stream).
 * With allow_sw_fallback=1 the public layer must rebuild on the codec
 * row's software engine, hand the *same* picture to it when nothing was
 * delivered (its first picture is a key picture), keep dts strictly
 * increasing, and report the switch through get_path/get_path_reason.
 * The failed NVENC session buffered nothing in low_latency mode, so no
 * picture may be lost. */

namespace {

/* SW round trip for a packet sequence; returns the delivered frames. */
std::vector<FrameSink::Frame> decode_packets_sw(
    const char* codec, const std::vector<Packet>& packets) {
    FrameSink fs;
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    if (ucodec_decoder_create(&dc, &d) != UCODEC_OK) return fs.frames;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : packets)
        ucodec_decoder_decode(d, p.bytes.data(), (int)p.bytes.size(), p.pts);
    ucodec_decoder_flush(d);
    ucodec_decoder_destroy(d);
    return fs.frames;
}

/* Creates an NVENC-only session (VAAPI must not answer first). */
ucodec_encoder* make_nvenc_session(const ucodec_enc_config& cfg) {
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&cfg, &e) != UCODEC_OK) return nullptr;
    return e;
}

/* ---------------- P1-5e helpers: 10-bit stream evidence ----------------
 *
 * The SPS is parsed straight out of the encoded Annex-B stream: the
 * profile_idc / bit-depth fields are the encoder's own declaration, not
 * something inferred from the decoder's delivery face. */
bool hevc_sps_is_main10(const std::vector<uint8_t>& stream,
                        ucodec::parse::HevcSps* out) {
    std::vector<ucodec::parse::RawNal> nals;
    if (!ucodec::parse::split_annexb(
            stream.data(), static_cast<int>(stream.size()), &nals))
        return false;
    ucodec::parse::HevcParamSets ps;
    for (const ucodec::parse::RawNal& n : nals) {
        /* split_annexb exposes the H.264 5-bit type; HEVC carries the
         * 6-bit unit type in the first header byte, MSB-first. */
        const int type = (n.data[0] >> 1) & 0x3f;
        if (type != 32 /* VPS */ && type != 33 /* SPS */ &&
            type != 34 /* PPS */)
            continue;
        if (n.size <= 2) continue;
        std::vector<uint8_t> scratch;
        const int rbsp_size = n.size - 2;
        const uint8_t* rbsp =
            ucodec::parse::unescape_rbsp(n.data + 2, rbsp_size, &scratch);
        const int unescaped = scratch.empty()
                                  ? rbsp_size
                                  : static_cast<int>(scratch.size());
        ucodec::parse::BitReader rb(rbsp, unescaped);
        /* The store mirrors FFmpeg: an SPS needs its VPS present. */
        if (type == 32) ps.put_vps(&rb);
        else if (type == 34) ps.put_pps(&rb);
        else if (!ps.put_sps(&rb)) return false;
    }
    const ucodec::parse::HevcSps* sps = ps.sps(0);
    if (!sps) return false;
    *out = *sps;
    return sps->ptl.profile_idc == 2 && sps->bit_depth == 10 &&
           sps->bit_depth_chroma == 10;
}

/* Decode all packets through the codec's software engine (prefer_hw=0):
 * the 10-bit delivery face is YUV420P10 and independent of the GPU. */
std::vector<FrameSink::Frame> decode_sw_frames(
    const char* codec, const std::vector<Packet>& packets) {
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    FrameSink fs;
    if (ucodec_decoder_create(&dc, &d) != UCODEC_OK) return fs.frames;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : packets)
        ucodec_decoder_decode(d, p.bytes.data(),
                              static_cast<int>(p.bytes.size()), p.pts);
    ucodec_decoder_flush(d);
    ucodec_decoder_destroy(d);
    return fs.frames;
}

double psnr10(const uint8_t* a, int stride_a, const uint8_t* b, int stride_b,
              int w, int h) {
    auto sample = [](const uint8_t* p) {
        return static_cast<uint16_t>(p[0] |
                                     (static_cast<uint16_t>(p[1]) << 8));
    };
    double mse = 0.0;
    for (int row = 0; row < h; ++row) {
        const uint8_t* pa = a + static_cast<size_t>(row) * stride_a;
        const uint8_t* pb = b + static_cast<size_t>(row) * stride_b;
        for (int x = 0; x < w; ++x) {
            const double d = static_cast<double>(sample(pa + 2 * x)) -
                             static_cast<double>(sample(pb + 2 * x));
            mse += d * d;
        }
    }
    mse /= static_cast<double>(w) * h;
    if (mse == 0.0) return 99.0;
    return 10.0 * std::log10((1023.0 * 1023.0) / mse);
}

} // namespace

TEST(Nvenc, RuntimeFallbackLowLatency) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    constexpr int kFrames = 20, kSwitch = 10;
    ucodec_enc_config c = enc_cfg("h264");
    ucodec_encoder* e = make_nvenc_session(c);
    ASSERT_NE(nullptr, e);
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < kFrames; ++i) {
        if (i == kSwitch) ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << "frame " << i;
    }
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));

    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    const char* why = ucodec_encoder_get_path_reason(e);
    ASSERT_NE(nullptr, why);
    EXPECT_NE(nullptr, std::strstr(why, "-> sw fallback")) << why;
    EXPECT_NE(nullptr, std::strstr(why, "nvenc")) << why;
    ucodec_encoder_destroy(e);

    /* Every picture exactly once (the failing frame was re-submitted to
     * the fresh software session, not dropped). */
    ASSERT_EQ(static_cast<size_t>(kFrames), sink.packets.size());
    std::vector<int64_t> pts;
    std::vector<int64_t> key_pts;
    for (const auto& p : sink.packets) {
        pts.push_back(p.pts);
        if (p.key) key_pts.push_back(p.pts);
    }
    std::sort(pts.begin(), pts.end());
    for (int64_t i = 0; i < kFrames; ++i)
        ASSERT_EQ(i, pts[static_cast<size_t>(i)]);
    /* Key pictures: frame 0 (NVENC session start) and the switch frame
     * (fresh software session's first picture). */
    std::sort(key_pts.begin(), key_pts.end());
    ASSERT_EQ(2u, key_pts.size());
    EXPECT_EQ(0, key_pts[0]);
    EXPECT_EQ(kSwitch, key_pts[1]);
    /* Low latency keeps dts == pts across the switch, strictly increasing. */
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts) << i;
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);

    EXPECT_EQ(static_cast<size_t>(kFrames),
              decode_packets_sw("h264", sink.packets).size());
}

/* Recording shape (bf=3): the failed NVENC session may hold pictures in
 * its reorder window - they are lost with the session (documented
 * discontinuity). Everything submitted from the switch on must arrive
 * exactly once, the switch frame is the resumed stream's key picture,
 * and the gap stays inside the reorder window. */
TEST(Nvenc, RuntimeFallbackRecording) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    constexpr int kFrames = 20, kSwitch = 10;
    ucodec_enc_config c = enc_cfg("h264");
    c.low_latency = 0;
    ucodec_encoder* e = make_nvenc_session(c);
    ASSERT_NE(nullptr, e);
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < kFrames; ++i) {
        if (i == kSwitch) ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << "frame " << i;
    }
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));

    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    const char* why = ucodec_encoder_get_path_reason(e);
    ASSERT_NE(nullptr, why);
    EXPECT_NE(nullptr, std::strstr(why, "-> sw fallback")) << why;
    ucodec_encoder_destroy(e);

    /* Delivered set: a contiguous prefix from 0, then the complete
     * suffix from the switch point. Every pts at most once. */
    std::set<int64_t> delivered;
    std::vector<int64_t> pts;
    std::vector<int64_t> key_pts_seen;
    for (const auto& p : sink.packets) {
        ASSERT_TRUE(delivered.insert(p.pts).second)
            << "duplicate pts " << p.pts;
        pts.push_back(p.pts);
        if (p.key) key_pts_seen.push_back(p.pts);
    }
    int64_t prefix = 0;
    while (delivered.count(prefix) && prefix < kSwitch) ++prefix;
    const int64_t lost = kSwitch - prefix;
    EXPECT_LE(lost, 4) << "reorder window is bf=3, lost " << lost;
    for (int64_t p = kSwitch; p < kFrames; ++p)
        EXPECT_EQ(1u, delivered.count(p)) << "picture " << p << " lost";
    EXPECT_EQ(1u, delivered.count(0));

    /* Exactly one key at the switch: the re-submitted picture starts the
     * software session (frame 0's key belongs to the NVENC session). */
    std::sort(key_pts_seen.begin(), key_pts_seen.end());
    for (int64_t k : key_pts_seen)
        EXPECT_TRUE(k == 0 || k == kSwitch) << "unexpected key " << k;
    EXPECT_EQ(1, std::count(key_pts_seen.begin(), key_pts_seen.end(), 0));
    EXPECT_EQ(1, std::count(key_pts_seen.begin(), key_pts_seen.end(), kSwitch));

    /* Decode order keeps increasing across the documented gap; the
     * stream decodes with exactly the delivered pictures. */
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts) << i;
    const auto frames = decode_packets_sw("h264", sink.packets);
    ASSERT_EQ(delivered.size(), frames.size());
}

/* allow_sw_fallback=0: the failure is reported, the hw path stays put
 * (the injected call never reached the impl, so the session keeps
 * working once the window is over), and the reason names the denial. */
TEST(Nvenc, RuntimeFallbackDenied) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    ucodec_enc_config c = enc_cfg("h264");
    c.allow_sw_fallback = 0;
    ucodec_encoder* e = make_nvenc_session(c);
    ASSERT_NE(nullptr, e);
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < 10; ++i) {
        if (i == 5) ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
        yuv.fill(i);
        const ucodec_status st = ucodec_encoder_encode_ram(
            e, &yuv.frame, PacketSink::cb, &sink);
        if (i == 5)
            EXPECT_EQ(UCODEC_ERR_HW_FAILED, st);
        else
            EXPECT_EQ(UCODEC_OK, st) << "frame " << i;
    }
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));

    EXPECT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e))
        << "fallback denied: the path must not change";
    const char* why = ucodec_encoder_get_path_reason(e);
    ASSERT_NE(nullptr, why);
    EXPECT_NE(nullptr, std::strstr(why, "sw fallback denied")) << why;
    /* Nine of ten pictures arrived; the failing submission is the one
     * loss and it was reported. */
    std::set<int64_t> pts;
    for (const auto& p : sink.packets) pts.insert(p.pts);
    EXPECT_EQ(0u, pts.count(5));
    EXPECT_EQ(9u, pts.size());
    ucodec_encoder_destroy(e);
}

/* Failure arriving *after* the engine delivered the picture (the shape
 * of an NVENC drain that emits ready frames and then fails to lock the
 * next one): the picture must not be submitted twice, and the next
 * picture must carry the forced IDR of the rebuilt session. */
TEST(Nvenc, RuntimeFallbackAfterOutput) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    constexpr int kFrames = 20, kSwitch = 10;
    ucodec_enc_config c = enc_cfg("h264");
    ucodec_encoder* e = make_nvenc_session(c);
    ASSERT_NE(nullptr, e);
    ASSERT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < kFrames; ++i) {
        if (i == kSwitch)
            ::setenv("UCODEC_INJECT_ENCODE_FAIL_AFTER_OUTPUT", "1", 1);
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << "frame " << i;
    }
    ::unsetenv("UCODEC_INJECT_ENCODE_FAIL_AFTER_OUTPUT");
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));

    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    const char* why = ucodec_encoder_get_path_reason(e);
    ASSERT_NE(nullptr, why);
    EXPECT_NE(nullptr, std::strstr(why, "-> sw fallback")) << why;
    ucodec_encoder_destroy(e);

    /* No duplicate: frame 10 was delivered by NVENC before the failure,
     * so 0..19 arrive exactly once (the software session starts at 11). */
    ASSERT_EQ(static_cast<size_t>(kFrames), sink.packets.size());
    std::vector<int64_t> pts;
    std::vector<int64_t> key_pts;
    for (const auto& p : sink.packets) {
        pts.push_back(p.pts);
        if (p.key) key_pts.push_back(p.pts);
    }
    std::sort(pts.begin(), pts.end());
    for (int64_t i = 0; i < kFrames; ++i)
        ASSERT_EQ(i, pts[static_cast<size_t>(i)]);
    /* Keys: frame 0 and frame 11 (the first picture the rebuilt session
     * encodes, forced by request_keyframe). */
    std::sort(key_pts.begin(), key_pts.end());
    ASSERT_EQ(2u, key_pts.size());
    EXPECT_EQ(0, key_pts[0]);
    EXPECT_EQ(kSwitch + 1, key_pts[1]);
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts) << i;
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);

    EXPECT_EQ(static_cast<size_t>(kFrames),
              decode_packets_sw("h264", sink.packets).size());
}

/* P1-2 x P1-3: a retarget accepted before the fallback must reach the
 * rebuilt software session (the live target, not the create-time one).
 * Same fallback shape twice; only the second run retargets to 4 Mbps
 * before the switch, and its post-switch window must spend distinctly
 * more bits. */
TEST(Nvenc, RuntimeFallbackKeepsLiveBitrate) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    ASSERT_NE(nullptr, h264);
    if (r.has_vaapi && h264->vaapi_enc)
        GTEST_SKIP() << "VAAPI takes priority over NVENC here";

    constexpr int kWarmup = 10, kWindow = 20;
    auto run = [&](int64_t target, long long* bytes_out) -> bool {
        ucodec_enc_config c = enc_cfg("h264");
        c.bitrate = 200000;
        ucodec_encoder* e = make_nvenc_session(c);
        if (!e) return false;
        if (ucodec_encoder_get_path(e) != UCODEC_PATH_NVENC) {
            ucodec_encoder_destroy(e);
            return false;
        }
        PacketSink sink;
        YuvFrame yuv;
        yuv.alloc(c.width, c.height);
        for (int i = 0; i < kWarmup; ++i) {
            fill_textured(&yuv, i);
            if (ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                          &sink) != UCODEC_OK) {
                ucodec_encoder_destroy(e);
                return false;
            }
        }
        if (target > 0 &&
            ucodec_encoder_set_bitrate(e, target) != UCODEC_OK) {
            ucodec_encoder_destroy(e);
            return false;
        }
        for (int i = kWarmup; i < kWarmup + kWindow; ++i) {
            if (i == kWarmup)
                ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
            fill_textured(&yuv, i);
            if (ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                          &sink) != UCODEC_OK) {
                ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
                ucodec_encoder_destroy(e);
                return false;
            }
        }
        ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
        if (ucodec_encoder_flush(e, PacketSink::cb, &sink) != UCODEC_OK) {
            ucodec_encoder_destroy(e);
            return false;
        }
        const bool ok = ucodec_encoder_get_path(e) == UCODEC_PATH_SW;
        ucodec_encoder_destroy(e);
        long long bytes = 0;
        for (const auto& p : sink.packets)
            if (p.pts >= kWarmup) bytes += static_cast<long long>(p.bytes.size());
        *bytes_out = bytes;
        return ok;
    };

    long long low = 0, high = 0;
    ASSERT_TRUE(run(0, &low));
    ASSERT_TRUE(run(4000000, &high));
    EXPECT_GT(low, 0);
    EXPECT_GT(high, low * 2)
        << "the rebuilt session kept the create-time target: low=" << low
        << " high=" << high;
}

/* ---------------- P1-5e: HEVC Main10 on NVENC ----------------
 *
 * The 10-bit session is gated by the driver's own capability bit
 * (NV_ENC_CAPS_SUPPORT_10BIT_ENCODE); a GPU without it answers
 * UNSUPPORTED at create and the chain falls through. Three independent
 * checks on the output: the SPS declares profile_idc 2 / bit_depth 10,
 * a software decode delivers every pts as YUV420P10, and per-plane PSNR
 * against the 10-bit source stays above the lossy threshold. Inputs
 * alternate between the planar and P010 faces. */
TEST(Nvenc, HevcTenBitRoundtrip) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_enc_config c = enc_cfg("hevc");
    c.bit_depth = 10;
    c.bitrate = 2000000;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK)
        GTEST_SKIP() << "GPU has no 10-bit hevc nvenc encoder";
    if (ucodec_encoder_get_path(e) != UCODEC_PATH_NVENC) {
        const std::string why = ucodec_encoder_get_path_reason(e);
        ucodec_encoder_destroy(e);
        GTEST_SKIP() << "nvenc slot not taken: " << why;
    }

    constexpr int kFrames = 8;
    constexpr int kWidth = 320, kHeight = 240;
    Yuv10Frame yuv;
    yuv.alloc(kWidth, kHeight);
    P010Frame p010;
    PacketSink sink;
    for (int i = 0; i < kFrames; ++i) {
        yuv.fill(i);
        const ucodec_frame* f = &yuv.frame;
        if (i % 2) {
            p010.from(yuv);
            f = &p010.frame;
        }
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, f, PacketSink::cb, &sink))
            << "frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    ASSERT_FALSE(sink.packets.empty());
    EXPECT_EQ(1, sink.packets.front().key);

    std::vector<uint8_t> stream;
    for (const auto& p : sink.packets)
        stream.insert(stream.end(), p.bytes.begin(), p.bytes.end());
    ucodec::parse::HevcSps sps;
    ASSERT_TRUE(hevc_sps_is_main10(stream, &sps))
        << "encoded stream does not declare HEVC Main 10";
    EXPECT_EQ(2, sps.ptl.profile_idc);
    EXPECT_EQ(10, sps.bit_depth);

    const auto frames = decode_sw_frames("hevc", sink.packets);
    ASSERT_EQ(static_cast<size_t>(kFrames), frames.size());
    std::vector<int> seen(kFrames, 0);
    for (const auto& f : frames) {
        EXPECT_EQ(UCODEC_FMT_YUV420P10, f.format);
        ASSERT_GE(f.pts, 0);
        ASSERT_LT(f.pts, kFrames);
        yuv.fill(static_cast<int>(f.pts));
        const int cw = kWidth / 2, ch = kHeight / 2;
        EXPECT_GT(psnr10(f.planes[0].data(), f.linesize[0], yuv.y.data(),
                         kWidth * 2, kWidth, kHeight),
                  32.0)
            << "Y pts " << f.pts;
        EXPECT_GT(psnr10(f.planes[1].data(), f.linesize[1], yuv.u.data(),
                         cw * 2, cw, ch),
                  32.0)
            << "U pts " << f.pts;
        EXPECT_GT(psnr10(f.planes[2].data(), f.linesize[2], yuv.v.data(),
                         cw * 2, cw, ch),
                  32.0)
            << "V pts " << f.pts;
        seen[static_cast<size_t>(f.pts)] = 1;
    }
    for (int i = 0; i < kFrames; ++i)
        EXPECT_TRUE(seen[static_cast<size_t>(i)]) << "missing pts " << i;
}

/* ---------------- TD-32: AV1 on NVENC (Ada+) ----------------
 *
 * AV1 Main carries 8- and 10-bit behind one profile GUID; the depth is
 * signalled only by the sequence header's colour_config bits. Two
 * independent checks: the bitstream's own sequence header (profile 0,
 * high_bitdepth) and a software decode (dav1d) that must deliver every
 * pts back. The 8-bit leg is the baseline that proves the AV1 encode
 * path itself; the 10-bit leg adds the P010/YUV420_10BIT input faces and
 * per-plane PSNR. */
TEST(Nvenc, Av1EightBitRoundtrip) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_enc_config c = enc_cfg("av1");
    c.bitrate = 2000000;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK)
        GTEST_SKIP() << "GPU has no av1 nvenc encoder";
    if (ucodec_encoder_get_path(e) != UCODEC_PATH_NVENC) {
        const std::string why = ucodec_encoder_get_path_reason(e);
        ucodec_encoder_destroy(e);
        GTEST_SKIP() << "nvenc slot not taken: " << why;
    }

    constexpr int kFrames = 8;
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    for (int i = 0; i < kFrames; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink))
            << "frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    ASSERT_FALSE(sink.packets.empty());
    EXPECT_EQ(1, sink.packets.front().key);

    std::vector<uint8_t> stream;
    for (const auto& p : sink.packets)
        stream.insert(stream.end(), p.bytes.begin(), p.bytes.end());
    ucodec::parse::Av1SequenceInfo seq;
    ASSERT_TRUE(ucodec::parse::parse_av1_sequence_header_obu(
        stream.data(), static_cast<int>(stream.size()), &seq))
        << "encoded stream has no AV1 sequence header";
    EXPECT_EQ(0, seq.seq_profile) << "AV1 Main profile";
    EXPECT_EQ(8, seq.bit_depth) << "sequence header must declare 8-bit";

    const auto frames = decode_sw_frames("av1", sink.packets);
    ASSERT_EQ(static_cast<size_t>(kFrames), frames.size());
    std::vector<int> seen(kFrames, 0);
    for (const auto& f : frames) {
        EXPECT_EQ(UCODEC_FMT_YUV420P, f.format);
        ASSERT_GE(f.pts, 0);
        ASSERT_LT(f.pts, kFrames);
        seen[static_cast<size_t>(f.pts)] = 1;
    }
    for (int i = 0; i < kFrames; ++i)
        EXPECT_TRUE(seen[static_cast<size_t>(i)]) << "missing pts " << i;
}

TEST(Nvenc, Av1TenBitRoundtrip) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_enc_config c = enc_cfg("av1");
    c.bit_depth = 10;
    c.bitrate = 2000000;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK)
        GTEST_SKIP() << "GPU has no 10-bit av1 nvenc encoder";
    if (ucodec_encoder_get_path(e) != UCODEC_PATH_NVENC) {
        const std::string why = ucodec_encoder_get_path_reason(e);
        ucodec_encoder_destroy(e);
        GTEST_SKIP() << "nvenc slot not taken: " << why;
    }

    constexpr int kFrames = 8;
    constexpr int kWidth = 320, kHeight = 240;
    Yuv10Frame yuv;
    yuv.alloc(kWidth, kHeight);
    P010Frame p010;
    PacketSink sink;
    for (int i = 0; i < kFrames; ++i) {
        yuv.fill(i);
        const ucodec_frame* f = &yuv.frame;
        if (i % 2) {
            p010.from(yuv);
            f = &p010.frame;
        }
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, f, PacketSink::cb, &sink))
            << "frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    ASSERT_FALSE(sink.packets.empty());
    EXPECT_EQ(1, sink.packets.front().key);

    std::vector<uint8_t> stream;
    for (const auto& p : sink.packets)
        stream.insert(stream.end(), p.bytes.begin(), p.bytes.end());
    ucodec::parse::Av1SequenceInfo seq;
    ASSERT_TRUE(ucodec::parse::parse_av1_sequence_header_obu(
        stream.data(), static_cast<int>(stream.size()), &seq))
        << "encoded stream has no AV1 sequence header";
    EXPECT_EQ(0, seq.seq_profile) << "AV1 Main profile";
    EXPECT_EQ(10, seq.bit_depth) << "sequence header must declare 10-bit";

    const auto frames = decode_sw_frames("av1", sink.packets);
    ASSERT_EQ(static_cast<size_t>(kFrames), frames.size());
    std::vector<int> seen(kFrames, 0);
    for (const auto& f : frames) {
        EXPECT_EQ(UCODEC_FMT_YUV420P10, f.format);
        ASSERT_GE(f.pts, 0);
        ASSERT_LT(f.pts, kFrames);
        yuv.fill(static_cast<int>(f.pts));
        const int cw = kWidth / 2, ch = kHeight / 2;
        EXPECT_GT(psnr10(f.planes[0].data(), f.linesize[0], yuv.y.data(),
                         kWidth * 2, kWidth, kHeight),
                  32.0)
            << "Y pts " << f.pts;
        EXPECT_GT(psnr10(f.planes[1].data(), f.linesize[1], yuv.u.data(),
                         cw * 2, cw, ch),
                  32.0)
            << "U pts " << f.pts;
        EXPECT_GT(psnr10(f.planes[2].data(), f.linesize[2], yuv.v.data(),
                         cw * 2, cw, ch),
                  32.0)
            << "V pts " << f.pts;
        seen[static_cast<size_t>(f.pts)] = 1;
    }
    for (int i = 0; i < kFrames; ++i)
        EXPECT_TRUE(seen[static_cast<size_t>(i)]) << "missing pts " << i;
}

/* ---- P1-6: colour description through the direct NVENC engine ---- */

namespace {

ucodec_color_info nv_sdr_color() {
    ucodec_color_info c{};
    c.primaries = 1; /* BT.709 */
    c.transfer = 1;
    c.matrix = 1;
    c.range = 1; /* full range: NVENC VUI carries the bit */
    return c;
}

ucodec_color_info nv_hdr_color() {
    ucodec_color_info c = nv_sdr_color();
    c.primaries = 9;
    c.transfer = 16;
    c.matrix = 9;
    c.mastering_display_present = 1;
    c.display_primaries_x[0] = 13250;
    c.display_primaries_y[0] = 34500;
    c.display_primaries_x[1] = 7500;
    c.display_primaries_y[1] = 3000;
    c.display_primaries_x[2] = 34000;
    c.display_primaries_y[2] = 16000;
    c.white_point_x = 15635;
    c.white_point_y = 16450;
    c.max_luminance = 10000000;
    c.min_luminance = 50;
    c.content_light_level_present = 1;
    c.max_content_light_level = 1000;
    c.max_pic_average_light_level = 400;
    return c;
}

/* Decode the packets on the software engine and read the description
 * back through the public tracker (the NVENC-written SPS VUI). */
ucodec_status nv_decode_color(const char* codec,
                              const std::vector<Packet>& packets,
                              size_t from, ucodec_color_info* out) {
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    ucodec_decoder* dec = nullptr;
    if (ucodec_decoder_create(&dc, &dec) != UCODEC_OK || !dec)
        return UCODEC_ERR_INTERNAL;
    FrameSink sink;
    ucodec_decoder_set_ram_cb(dec, FrameSink::cb, &sink);
    ucodec_status st = UCODEC_OK;
    for (size_t i = from; i < packets.size(); ++i) {
        st = ucodec_decoder_decode(dec, packets[i].bytes.data(),
                                   static_cast<int>(packets[i].bytes.size()),
                                   packets[i].pts);
        if (st != UCODEC_OK) break;
    }
    if (st == UCODEC_OK) st = ucodec_decoder_flush(dec);
    if (st == UCODEC_OK) st = ucodec_decoder_get_color_info(dec, out);
    ucodec_decoder_destroy(dec);
    return st;
}

void nv_expect_color(const ucodec_color_info& want,
                     const ucodec_color_info& got) {
    EXPECT_EQ(want.primaries, got.primaries);
    EXPECT_EQ(want.transfer, got.transfer);
    EXPECT_EQ(want.matrix, got.matrix);
    EXPECT_EQ(want.range, got.range);
    EXPECT_EQ(0, got.mastering_display_present);
    EXPECT_EQ(0, got.content_light_level_present);
}

} // namespace

TEST(Nvenc, ColorInfoSdrRoundtrip) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    for (const char* codec : {"h264", "hevc"}) {
        ucodec_enc_config c = enc_cfg(codec);
        ucodec_encoder* e = nullptr;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e)) << codec;
        if (ucodec_encoder_get_path(e) != UCODEC_PATH_NVENC) {
            const std::string why = ucodec_encoder_get_path_reason(e);
            ucodec_encoder_destroy(e);
            GTEST_SKIP() << "nvenc slot not taken: " << why;
        }
        const ucodec_color_info color = nv_sdr_color();
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_color_info(e, &color))
            << codec;
        PacketSink sink;
        YuvFrame yuv;
        yuv.alloc(c.width, c.height);
        for (int i = 0; i < 4; ++i) {
            yuv.fill(i);
            yuv.frame.pts = i;
            ASSERT_EQ(UCODEC_OK,
                      ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                                &sink))
                << codec << " frame " << i;
        }
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
        ucodec_encoder_destroy(e);
        ASSERT_FALSE(sink.packets.empty()) << codec;
        ucodec_color_info got{};
        ASSERT_EQ(UCODEC_OK, nv_decode_color(codec, sink.packets, 0, &got))
            << codec;
        nv_expect_color(color, got);
    }
}

TEST(Nvenc, ColorInfoHdr10Refused) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_enc_config c = enc_cfg("hevc");
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    if (ucodec_encoder_get_path(e) != UCODEC_PATH_NVENC) {
        const std::string why = ucodec_encoder_get_path_reason(e);
        ucodec_encoder_destroy(e);
        GTEST_SKIP() << "nvenc slot not taken: " << why;
    }
    const ucodec_color_info hdr = nv_hdr_color();
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_set_color_info(e, &hdr));
    /* The refused call left the session usable. */
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    PacketSink sink;
    yuv.fill(0);
    yuv.frame.pts = 0;
    EXPECT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb, &sink));
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);
}

TEST(Nvenc, ColorInfoSurvivesRuntimeFallback) {
    if (!nvenc_available()) UC_SKIP_NO_HW("nv", "no NVENC on this machine/build");
    ucodec_enc_config c = enc_cfg("h264");
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    if (ucodec_encoder_get_path(e) != UCODEC_PATH_NVENC) {
        const std::string why = ucodec_encoder_get_path_reason(e);
        ucodec_encoder_destroy(e);
        GTEST_SKIP() << "nvenc slot not taken: " << why;
    }
    const ucodec_color_info color = nv_sdr_color();
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_color_info(e, &color));

    PacketSink sink;
    YuvFrame yuv;
    yuv.alloc(c.width, c.height);
    for (int i = 0; i < 3; ++i) {
        yuv.fill(i);
        yuv.frame.pts = i;
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    const size_t before = sink.packets.size();

    ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "1", 1);
    yuv.fill(10);
    yuv.frame.pts = 10;
    const ucodec_status injected = ucodec_encoder_encode_ram(
        e, &yuv.frame, PacketSink::cb, &sink);
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    ASSERT_EQ(UCODEC_OK, injected);
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    for (int i = 11; i < 14; ++i) {
        yuv.fill(i);
        yuv.frame.pts = i;
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);
    ASSERT_GT(sink.packets.size(), before);

    /* The resumed segment starts on the software session's IDR and must
     * carry the same description (cfg.has_color rides into the P1-3
     * rebuild). */
    ucodec_color_info got{};
    ASSERT_EQ(UCODEC_OK, nv_decode_color("h264", sink.packets, before, &got));
    nv_expect_color(color, got);
}
