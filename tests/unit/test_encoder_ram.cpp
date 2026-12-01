// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Encoder RAM tests (software path forced; VAAPI RAM is exercised by the
 * same assertions on capable CI machines via prefer_hw=1 in the "ok"
 * fallback runner and by E2E-1). */
#include "test_util.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#endif

#include <gtest/gtest.h>

#if defined(__SANITIZE_ADDRESS__)
#define UCODEC_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define UCODEC_TEST_ASAN 1
#endif
#endif

using namespace ucodec_test;

namespace {

ucodec_encoder* make_enc(const char* codec, int w, int h, int64_t bitrate,
                         int low_latency = 1) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = w;
    c.height = h;
    c.fps = 30;
    c.bitrate = bitrate;
    c.low_latency = low_latency;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    return e;
}

int encode_n(ucodec_encoder* e, ucodec_test::YuvFrame* yuv, int n,
             ucodec_test::PacketSink* sink) {
    for (int i = 0; i < n; ++i) {
        yuv->fill(i);
        ucodec_status st =
            ucodec_encoder_encode_ram(e, &yuv->frame, PacketSink::cb, sink);
        if (st != UCODEC_OK) return st;
    }
    return ucodec_encoder_flush(e, PacketSink::cb, sink);
}

/* Packet bytes only - no per-packet copies, so the RSS reading is not
 * polluted by the test's own retention. */
void count_bytes(const uint8_t*, int size, int64_t, int64_t, int, void* user) {
    *static_cast<long long*>(user) += size;
}

long rss_kb() {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "VmRSS:", 6) == 0) {
            std::sscanf(line + 6, "%ld", &kb);
            break;
        }
    }
    std::fclose(f);
    return kb;
}

} // namespace

TEST(EncoderRam, H264RoundTrip) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000);
    ASSERT_NE(nullptr, e);
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 30, &sink));

    /* 1. produced an Annex-B stream */
    ASSERT_FALSE(sink.packets.empty());
    for (const auto& p : sink.packets)
        EXPECT_TRUE(ucodec_test::has_startcode(p.bytes.data(), p.bytes.size()));

    /* 2. first packet carries a keyframe (IDR/SPS) */
    EXPECT_TRUE(ucodec_test::packet_is_keyframe_h264(sink.packets.front().bytes.data(),
                                                     sink.packets.front().bytes.size()));

    /* 3. round trip: decode our own output, frame count must match */
    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : sink.packets)
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, p.bytes.data(),
                                                   static_cast<int>(p.bytes.size()),
                                                   p.pts));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(30u, fs.frames.size());
    if (!fs.frames.empty()) {
        EXPECT_EQ(320, fs.frames[0].width);
        EXPECT_EQ(240, fs.frames[0].height);
        EXPECT_EQ(UCODEC_FMT_YUV420P, fs.frames[0].format);
    }
    ucodec_decoder_destroy(d);
    ucodec_encoder_destroy(e);
}

TEST(EncoderRam, HevcRoundTrip) {
    ucodec_encoder* e = make_enc("hevc", 320, 240, 800000);
    ASSERT_NE(nullptr, e);

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 10, &sink));
    ASSERT_FALSE(sink.packets.empty());

    ucodec_dec_config dc{};
    dc.codec = "hevc";
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : sink.packets)
        ucodec_decoder_decode(d, p.bytes.data(),
                              static_cast<int>(p.bytes.size()), p.pts);
    ucodec_decoder_flush(d);
    EXPECT_EQ(10u, fs.frames.size());
    ucodec_decoder_destroy(d);
    ucodec_encoder_destroy(e);
}

/* VP9/AV1 rows bind libvpx / SVT-AV1 directly (no libavcodec). If create
 * fails at runtime (e.g. the shared library is unavailable), the test
 * SKIPs on SW_FAILED - never pretend the row works. */
static void ModernSwRoundTrip(const char* codec, int frames) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    const ucodec_status st = ucodec_encoder_create(&c, &e);
    if (st != UCODEC_OK) {
        ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
        ASSERT_EQ(nullptr, e);
        GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
    }

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, frames, &sink));
    ASSERT_FALSE(sink.packets.empty());
    /* No Annex-B here: VP8/VP9 are raw frame sequences, AV1 is
     * low-overhead OBU - the packet shape check is the decoder round
     * trip itself. */
    EXPECT_EQ(1, sink.packets.front().key) << codec;

    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : sink.packets)
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, p.bytes.data(),
                                         static_cast<int>(p.bytes.size()),
                                         p.pts));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(static_cast<size_t>(frames), fs.frames.size()) << codec;
    if (!fs.frames.empty()) {
        EXPECT_EQ(320, fs.frames[0].width) << codec;
        EXPECT_EQ(240, fs.frames[0].height) << codec;
    }
    /* TD-14: a one-frame-per-packet stream keeps the caller's pts on
     * every delivered frame (the multi-frame rules extend this
     * contract, they do not replace it) */
    for (size_t k = 0; k < fs.frames.size(); ++k)
        EXPECT_EQ(sink.packets[k].pts, fs.frames[k].pts)
            << codec << " frame " << k;
    ucodec_decoder_destroy(d);
    ucodec_encoder_destroy(e);
}

TEST(EncoderRam, Vp8RoundTrip) { ModernSwRoundTrip("vp8", 10); }

TEST(EncoderRam, Vp9RoundTrip) { ModernSwRoundTrip("vp9", 10); }

TEST(EncoderRam, Av1RoundTrip) {
    /* SVT-AV1 low-latency preset 10: fast enough for a unit-test budget
     * at 320x240. */
    ModernSwRoundTrip("av1", 6);
}

TEST(EncoderRam, Av1InputRetentionBounded) {
    /* SVT-AV1 input-retention gate: svt_av1_enc_send_picture() copies the planes into the
     * library's own buffers before returning (SVT-AV1 1.7
     * EbEncHandle.c: copy_input_buffer), so the engine must not retain
     * submitted frames. The pre-fix engine kept one 320x240 frame
     * (~115 kB) per submit until flush: +207 MB over the 1800-frame
     * window below. The window starts after a 600-frame warmup so
     * libSVT's fixed pools and rate-control tables are already
     * resident; the fixed engine measured +16 kB over the window. */
    constexpr int kWidth = 320, kHeight = 240;
    constexpr int kWarmup = 600, kChecked = 1800; /* 60 s at 30 fps */
    constexpr long kToleranceKb = 16 * 1024;      /* 16 MiB */

    ucodec_encoder* e = make_enc("av1", kWidth, kHeight, 8000000);
    if (!e) GTEST_SKIP() << "av1 SW encoder not in build";

    YuvFrame yuv;
    yuv.alloc(kWidth, kHeight);
    long long bytes = 0;
    for (int i = 0; i < kWarmup; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, count_bytes, &bytes));
    }
    const long rss_warm = rss_kb();
    ASSERT_GE(rss_warm, 0) << "cannot read /proc/self/status";
    for (int i = kWarmup; i < kWarmup + kChecked; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, count_bytes, &bytes));
    }
    const long rss_end = rss_kb();
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_flush(e, count_bytes, &bytes));
    ucodec_encoder_destroy(e);

#if defined(UCODEC_TEST_ASAN)
    (void)rss_end;
    (void)kToleranceKb;
    GTEST_LOG_(INFO) << "RSS gate is release-only (ASan quarantine keeps "
                        "freed buffers resident)";
#else
    EXPECT_GT(bytes, 0) << "encoder produced no packets";
    EXPECT_LE(rss_end - rss_warm, kToleranceKb)
        << "SVT-AV1 RSS grew " << (rss_end - rss_warm) << " kB over "
        << kChecked << " frames - submitted input is being retained?";
#endif
}

TEST(EncoderRam, LowLatencyDeliversImmediately) {
    /* zerolatency tune: every frame must produce its packet in the same
     * encode call (no B-frame reordering delay). h264/x265 zerolatency
     * and libvpx realtime with lag 0 all have this shape; SVT-AV1 keeps
     * its PPCS pipeline (preset 10 measured 2 frames of latency), so the
     * av1 row is covered by the round-trip tests instead. */
    for (const char* codec : {"h264", "hevc", "vp8", "vp9"}) {
        ucodec_encoder* e = make_enc(codec, 320, 240, 800000,
                                     /*low_latency=*/1);
        ASSERT_NE(nullptr, e) << codec;
        ucodec_test::YuvFrame yuv;
        yuv.alloc(320, 240);
        ucodec_test::PacketSink sink;
        for (int i = 0; i < 10; ++i) {
            sink.clear();
            yuv.fill(i);
            ASSERT_EQ(UCODEC_OK,
                      ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                                &sink))
                << codec;
            EXPECT_GE(sink.packets.size(), 1u) << codec << " frame " << i;
        }
        ucodec_encoder_destroy(e);
    }
}

TEST(EncoderRam, BFrameRecordingSemantics) {
    /* S7: low_latency=0 allows B-frames. Packets arrive in decode order
     * with dts running ahead of pts; the callback also carries the
     * encoder's own key flag. All four contracts are asserted here on
     * the SW path (deterministic on every machine). */
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000, /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));

    const int n = 40;
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, n, &sink));

    /* 1. one packet per frame, nothing lost in the reorder */
    ASSERT_EQ(static_cast<size_t>(n), sink.packets.size());

    /* 2. dts strictly increasing across the whole session (decode order) */
    for (size_t i = 1; i < sink.packets.size(); ++i)
        ASSERT_LT(sink.packets[i - 1].dts, sink.packets[i].dts)
            << "packet " << i;

    /* 3. pts set == input frame order (presentation may be shuffled) */
    std::vector<int64_t> pts_sorted;
    pts_sorted.reserve(sink.packets.size());
    for (const auto& p : sink.packets) pts_sorted.push_back(p.pts);
    std::sort(pts_sorted.begin(), pts_sorted.end());
    for (int64_t i = 0; i < n; ++i)
        ASSERT_EQ(i, pts_sorted[static_cast<size_t>(i)]);

    /* 4. key flag: first packet is key, and the count matches the
     *    NAL-level keyframe packets in the stream. */
    EXPECT_EQ(1, sink.packets.front().key);
    int keys = 0, nal_keys = 0;
    for (const auto& p : sink.packets) {
        keys += p.key;
        nal_keys += ucodec_test::packet_is_keyframe_h264(p.bytes.data(),
                                                         p.bytes.size());
    }
    EXPECT_EQ(nal_keys, keys);
    EXPECT_GE(keys, 1);

    /* 5. round trip through the reordering: decode-order input must
     *    yield all n frames, presentation order, no loss. */
    ucodec_dec_config dc{};
    dc.codec = "h264";
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&dc, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : sink.packets)
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, p.bytes.data(),
                                                   static_cast<int>(p.bytes.size()),
                                                   p.pts));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ASSERT_EQ(static_cast<size_t>(n), fs.frames.size());
    std::vector<int64_t> dec_pts;
    for (const auto& f : fs.frames) dec_pts.push_back(f.pts);
    std::sort(dec_pts.begin(), dec_pts.end());
    for (int64_t i = 0; i < n; ++i)
        ASSERT_EQ(i, dec_pts[static_cast<size_t>(i)]);
    ucodec_decoder_destroy(d);
    ucodec_encoder_destroy(e);
}

/* ---------------- P1-1: keyframe request ---------------- */

/* Decode a complete SW packet stream back through the same codec's
 * software decoder (the engines' own round-trip reference). */
static std::vector<ucodec_test::FrameSink::Frame> decode_sw_stream(
    const char* codec, const std::vector<ucodec_test::Packet>& packets) {
    ucodec_dec_config dc{};
    dc.codec = codec;
    dc.prefer_hw = 0;
    dc.allow_sw_fallback = 1;
    dc.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ucodec_test::FrameSink fs;
    if (ucodec_decoder_create(&dc, &d) != UCODEC_OK) return fs.frames;
    ucodec_decoder_set_ram_cb(d, ucodec_test::FrameSink::cb, &fs);
    for (const auto& p : packets)
        ucodec_decoder_decode(d, p.bytes.data(),
                              static_cast<int>(p.bytes.size()), p.pts);
    ucodec_decoder_flush(d);
    ucodec_decoder_destroy(d);
    return fs.frames;
}

TEST(EncoderRam, Vp8RecordingFlushDrainsTail) {
    /* Recording keeps libvpx's lookahead, so the tail only appears on
     * flush; the multi-call EOS drain must still deliver every picture. */
    ucodec_encoder* e = make_enc("vp8", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 12, &sink));
    ucodec_encoder_destroy(e);
    EXPECT_EQ(12u, decode_sw_stream("vp8", sink.packets).size());
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
}

/* P1-1 scenario: `warmup` frames (GOP is 60 at 30 fps, so no periodic
 * IDR yet), then `requests` queued IDRs, then `after` frames + flush. */
static std::vector<ucodec_test::Packet> keyframe_run(
    ucodec_encoder* e, ucodec_test::YuvFrame* yuv, int warmup, int requests,
    int after) {
    ucodec_test::PacketSink sink;
    for (int i = 0; i < warmup; ++i) {
        yuv->fill(i);
        EXPECT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 e, &yuv->frame, PacketSink::cb, &sink))
            << "frame " << i;
    }
    for (int r = 0; r < requests; ++r)
        EXPECT_EQ(UCODEC_OK, ucodec_encoder_request_keyframe(e));
    for (int i = warmup; i < warmup + after; ++i) {
        yuv->fill(i);
        EXPECT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(
                                 e, &yuv->frame, PacketSink::cb, &sink))
            << "frame " << i;
    }
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    return sink.packets;
}

/* P1-1 low-latency case, all SW engines. Delivery timing differs by
 * engine: x264/x265 emit the forced IDR in the same call, libvpx keeps
 * g_lag_in_frames (default 25) worth of packets, and SVT-AV1 restarts
 * its session (1.7 refuses in-session force_key_frames), so its
 * buffered packets surface first. The contract asserted here is the
 * submission-order one: exactly the requested pictures are key, no
 * earlier/later key leaks in, dts stays strictly monotonic, the
 * low-latency dts == pts identity holds, and the stream still decodes
 * through its own decoder. */
static void keyframe_request_sw(const char* codec) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    const ucodec_status st = ucodec_encoder_create(&c, &e);
    if (st != UCODEC_OK) {
        ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
        ASSERT_EQ(nullptr, e);
        GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
    }
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e)) << codec;

    YuvFrame yuv;
    yuv.alloc(320, 240);
    constexpr int kWarmup = 5;
    constexpr int kAfter = 5;
    auto packets = keyframe_run(e, &yuv, kWarmup, /*requests=*/1, kAfter);
    ucodec_encoder_destroy(e);

    /* Exactly one post-warmup key packet, at the requested frame. */
    int keys = 0;
    for (const auto& p : packets) {
        if (p.pts < kWarmup) continue;
        keys += p.key;
        if (p.key) {
            EXPECT_EQ(kWarmup, p.pts) << codec;
        }
    }
    EXPECT_EQ(1, keys) << codec;
    EXPECT_EQ(static_cast<size_t>(kWarmup + kAfter), packets.size())
        << codec;

    /* dts strictly monotonic; low latency keeps dts == pts. */
    for (size_t i = 1; i < packets.size(); ++i)
        EXPECT_LT(packets[i - 1].dts, packets[i].dts) << codec;
    for (const auto& p : packets) EXPECT_EQ(p.pts, p.dts) << codec;

    /* The mid-stream IDR keeps the stream decodable, all frames. */
    const auto frames = decode_sw_stream(codec, packets);
    ASSERT_EQ(static_cast<size_t>(kWarmup + kAfter), frames.size())
        << codec;
    for (size_t i = 0; i < frames.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), frames[i].pts) << codec;
}

/* Two queued requests = the next two submitted pictures are IDRs. */
static void keyframe_request_sw_two(const char* codec) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    const ucodec_status st = ucodec_encoder_create(&c, &e);
    if (st != UCODEC_OK) {
        ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
        ASSERT_EQ(nullptr, e);
        GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
    }
    YuvFrame yuv;
    yuv.alloc(320, 240);
    constexpr int kWarmup = 5;
    constexpr int kAfter = 5;
    auto packets = keyframe_run(e, &yuv, kWarmup, /*requests=*/2, kAfter);
    ucodec_encoder_destroy(e);

    std::vector<int64_t> key_pts;
    for (const auto& p : packets)
        if (p.key && p.pts >= kWarmup) key_pts.push_back(p.pts);
    ASSERT_EQ(2u, key_pts.size()) << codec;
    EXPECT_EQ(kWarmup, key_pts[0]) << codec;
    EXPECT_EQ(kWarmup + 1, key_pts[1]) << codec;
    for (size_t i = 1; i < packets.size(); ++i)
        EXPECT_LT(packets[i - 1].dts, packets[i].dts) << codec;
    EXPECT_EQ(static_cast<size_t>(kWarmup + kAfter),
              decode_sw_stream(codec, packets).size())
        << codec;
}

/* Recording sessions (B-frames) keep the forced-IDR promise too: the
 * requested picture's own packet is the IDR; earlier reorder-window
 * packets are still delivered first, and dts stays monotonic. */
static void keyframe_request_recording(const char* codec) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 2000000;
    c.low_latency = 0;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    const ucodec_status st = ucodec_encoder_create(&c, &e);
    if (st != UCODEC_OK) {
        ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
        ASSERT_EQ(nullptr, e);
        GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
    }
    YuvFrame yuv;
    yuv.alloc(320, 240);
    constexpr int kWarmup = 10;
    constexpr int kAfter = 10;
    auto packets = keyframe_run(e, &yuv, kWarmup, /*requests=*/1, kAfter);
    ucodec_encoder_destroy(e);

    std::vector<int64_t> key_pts;
    for (const auto& p : packets)
        if (p.key) key_pts.push_back(p.pts);
    ASSERT_EQ(2u, key_pts.size()) << codec; /* frame 0 + the request */
    EXPECT_EQ(0, key_pts[0]) << codec;
    EXPECT_EQ(kWarmup, key_pts[1]) << codec;

    /* decode order: dts strictly increasing, pts a permutation of 0..N-1 */
    for (size_t i = 1; i < packets.size(); ++i)
        EXPECT_LT(packets[i - 1].dts, packets[i].dts) << codec;
    std::vector<int64_t> pts;
    for (const auto& p : packets) pts.push_back(p.pts);
    std::sort(pts.begin(), pts.end());
    for (int64_t i = 0; i < kWarmup + kAfter; ++i)
        ASSERT_EQ(i, pts[static_cast<size_t>(i)]) << codec;

    const auto frames = decode_sw_stream(codec, packets);
    ASSERT_EQ(static_cast<size_t>(kWarmup + kAfter), frames.size())
        << codec;
    std::vector<int64_t> dec_pts;
    for (const auto& f : frames) dec_pts.push_back(f.pts);
    std::sort(dec_pts.begin(), dec_pts.end());
    for (int64_t i = 0; i < kWarmup + kAfter; ++i)
        ASSERT_EQ(i, dec_pts[static_cast<size_t>(i)]) << codec;
}

TEST(EncoderRam, KeyframeRequestH264) { keyframe_request_sw("h264"); }
TEST(EncoderRam, KeyframeRequestHevc) { keyframe_request_sw("hevc"); }
TEST(EncoderRam, KeyframeRequestVp8) { keyframe_request_sw("vp8"); }
TEST(EncoderRam, KeyframeRequestVp9) { keyframe_request_sw("vp9"); }
TEST(EncoderRam, KeyframeRequestAv1) { keyframe_request_sw("av1"); }
TEST(EncoderRam, KeyframeRequestQueuedH264) {
    keyframe_request_sw_two("h264");
}
TEST(EncoderRam, KeyframeRequestQueuedVp8) {
    keyframe_request_sw_two("vp8");
}
TEST(EncoderRam, KeyframeRequestQueuedVp9) {
    keyframe_request_sw_two("vp9");
}
TEST(EncoderRam, KeyframeRequestQueuedAv1) {
    keyframe_request_sw_two("av1");
}
TEST(EncoderRam, KeyframeRequestRecordingVp8) {
    keyframe_request_recording("vp8");
}
TEST(EncoderRam, KeyframeRequestRecordingH264) {
    keyframe_request_recording("h264");
}
TEST(EncoderRam, KeyframeRequestRecordingHevc) {
    keyframe_request_recording("hevc");
}

TEST(EncoderRam, KeyframeRequestSurvivesEmptyFlush) {
    /* A request queued on a session that has not submitted a frame is
     * not consumed by flush; the first picture is an IDR anyway and the
     * request is consumed by it (no extra IDR on frame 1). */
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000, 1);
    ASSERT_NE(nullptr, e);
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_request_keyframe(e));
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    EXPECT_TRUE(sink.packets.empty());
    for (int i = 0; i < 3; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    int key_pts_after_zero = 0;
    for (const auto& p : sink.packets) {
        if (p.pts == 0) {
            EXPECT_EQ(1, p.key);
        }
        if (p.pts > 0) key_pts_after_zero += p.key;
    }
    EXPECT_EQ(0, key_pts_after_zero);
    ucodec_encoder_destroy(e);
}

/* ---------------- P1-2: dynamic bitrate ---------------- */

namespace {

/* Frames per measured window: kept under the fps*2 GOP so the only key
 * pictures in a run are frame 0 and a restart point. */
constexpr int kBrWindow = 20;

long long bytes_in_window(const std::vector<ucodec_test::Packet>& packets,
                          int64_t from, int64_t to) {
    long long sum = 0;
    for (const auto& p : packets)
        if (p.pts >= from && p.pts < to)
            sum += static_cast<long long>(p.bytes.size());
    return sum;
}

/* Collect the key pts of a stream. */
std::vector<int64_t> key_pts_of(const std::vector<ucodec_test::Packet>& pkts) {
    std::vector<int64_t> keys;
    for (const auto& p : pkts)
        if (p.key) keys.push_back(p.pts);
    return keys;
}

} // namespace

/* P1-2 low-latency case, all SW engines: 40 warmup frames at 200 kbps,
 * 40 measured frames, retarget to 4 Mbps, 40 measured frames, flush.
 * The window bytes must follow the target; the session object and path
 * stay put; every submitted frame is still delivered exactly once and
 * the stream still decodes. Engines that restart (x264/x265/SVT-AV1)
 * add one key picture at the retarget point; libvpx does not. */
static void bitrate_reconfigure_sw(const char* codec) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 200000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    const ucodec_status st = ucodec_encoder_create(&c, &e);
    if (st != UCODEC_OK) {
        ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
        ASSERT_EQ(nullptr, e);
        GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
    }
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e)) << codec;

    constexpr int kChange = 2 * kBrWindow;
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    for (int i = 0; i < kChange; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << codec << " frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 4000000)) << codec;
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e)) << codec;
    for (int i = kChange; i < kChange + kBrWindow; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << codec << " frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink))
        << codec;
    ucodec_encoder_destroy(e);

    const long long low = bytes_in_window(sink.packets, kBrWindow, kChange);
    const long long high =
        bytes_in_window(sink.packets, kChange, kChange + kBrWindow);
    EXPECT_GT(low, 0) << codec;
    EXPECT_GT(high, low * 2)
        << codec << " window did not follow the target: low=" << low
        << " high=" << high;

    /* No frame lost or duplicated by the retarget; LL keeps dts == pts. */
    ASSERT_EQ(static_cast<size_t>(3 * kBrWindow), sink.packets.size())
        << codec;
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts)
            << codec << " packet " << i;
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts) << codec;

    /* Key pictures: frame 0 plus, for restart engines, the first frame
     * of the retargeted session. libvpx retargets in place (no key). */
    for (int64_t pts : key_pts_of(sink.packets))
        EXPECT_TRUE(pts == 0 || pts == kChange) << codec << " key at " << pts;

    const auto frames = decode_sw_stream(codec, sink.packets);
    ASSERT_EQ(static_cast<size_t>(3 * kBrWindow), frames.size()) << codec;
    for (size_t i = 0; i < frames.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), frames[i].pts) << codec;
}

/* VP8's libvpx rate control has a much narrower operating range than
 * VP9: on the 320x240 hard-content gate a direct libvpx VP8 encode at an
 * 800 kbps target measured ~1.66 Mbps, and at 4 Mbps it saturated near
 * 1.3-1.8 Mbps (reproduced with a standalone vpx_codec_vp8_cx harness,
 * so this is upstream, not the adapter). The generic ±20% swing and 2x
 * retarget gates therefore stay on h264/hevc/vp9/av1; VP8's retarget
 * contract is covered here: the call succeeds in place, the session
 * keeps its path, no frame is lost, dts stays monotonic and the stream
 * still decodes. */
TEST(EncoderRam, Vp8BitrateRetargetKeepsSession) {
    ucodec_encoder* e = make_enc("vp8", 320, 240, 800000,
                                 /*low_latency=*/1);
    ASSERT_NE(nullptr, e);
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    for (int i = 0; i < 20; ++i) {
        ucodec_test::fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 2000000));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    for (int i = 20; i < 40; ++i) {
        ucodec_test::fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    ASSERT_EQ(40u, sink.packets.size());
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);
    EXPECT_EQ(40u, decode_sw_stream("vp8", sink.packets).size());
}

/* Recording sessions (B-frames/lookahead): the retarget must not lose a
 * frame, keep dts strictly monotonic across the session restart and keep
 * the presentation set intact. */
static void bitrate_reconfigure_recording(const char* codec) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 2000000;
    c.low_latency = 0;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    const ucodec_status st = ucodec_encoder_create(&c, &e);
    if (st != UCODEC_OK) {
        ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
        GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
    }

    constexpr int kWarmup = 20, kAfter = 20;
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    for (int i = 0; i < kWarmup; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << codec << " frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 4000000)) << codec;
    for (int i = kWarmup; i < kWarmup + kAfter; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << codec << " frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink))
        << codec;
    ucodec_encoder_destroy(e);

    ASSERT_EQ(static_cast<size_t>(kWarmup + kAfter), sink.packets.size())
        << codec;
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts)
            << codec << " packet " << i;
    std::vector<int64_t> pts;
    for (const auto& p : sink.packets) pts.push_back(p.pts);
    std::sort(pts.begin(), pts.end());
    for (int64_t i = 0; i < kWarmup + kAfter; ++i)
        ASSERT_EQ(i, pts[static_cast<size_t>(i)]) << codec;
    for (int64_t k : key_pts_of(sink.packets))
        EXPECT_TRUE(k == 0 || k == kWarmup) << codec << " key at " << k;

    const auto frames = decode_sw_stream(codec, sink.packets);
    ASSERT_EQ(static_cast<size_t>(kWarmup + kAfter), frames.size()) << codec;
    std::vector<int64_t> dec_pts;
    for (const auto& f : frames) dec_pts.push_back(f.pts);
    std::sort(dec_pts.begin(), dec_pts.end());
    for (int64_t i = 0; i < kWarmup + kAfter; ++i)
        ASSERT_EQ(i, dec_pts[static_cast<size_t>(i)]) << codec;
}

TEST(EncoderRam, BitrateReconfigureH264) { bitrate_reconfigure_sw("h264"); }
TEST(EncoderRam, BitrateReconfigureHevc) { bitrate_reconfigure_sw("hevc"); }
TEST(EncoderRam, BitrateReconfigureVp9) { bitrate_reconfigure_sw("vp9"); }
TEST(EncoderRam, BitrateReconfigureAv1) { bitrate_reconfigure_sw("av1"); }
TEST(EncoderRam, BitrateReconfigureRecordingH264) {
    bitrate_reconfigure_recording("h264");
}
TEST(EncoderRam, BitrateReconfigureRecordingHevc) {
    bitrate_reconfigure_recording("hevc");
}

TEST(EncoderRam, BitrateReconfigureDownH264) {
    /* The other direction: a running 4 Mbps session retargets to
     * 200 kbps and the window must shrink, not just grow. */
    ucodec_encoder* e = make_enc("h264", 320, 240, 4000000, /*low_latency=*/1);
    ASSERT_NE(nullptr, e);
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    for (int i = 0; i < 2 * kBrWindow; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 200000));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    for (int i = 2 * kBrWindow; i < 3 * kBrWindow; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    const long long before =
        bytes_in_window(sink.packets, kBrWindow, 2 * kBrWindow);
    const long long after =
        bytes_in_window(sink.packets, 2 * kBrWindow, 3 * kBrWindow);
    EXPECT_GT(before, 0);
    EXPECT_LT(after * 2, before)
        << "window did not follow the lower target: before=" << before
        << " after=" << after;
    ASSERT_EQ(static_cast<size_t>(3 * kBrWindow), sink.packets.size());
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);
    EXPECT_EQ(static_cast<size_t>(3 * kBrWindow),
              decode_sw_stream("h264", sink.packets).size());
}

/* Retarget before the first picture: x264 has not opened yet (params are
 * updated), x265 is open but has nothing buffered (restart without a
 * drain), libvpx config_set applies before the first frame and SVT-AV1
 * reopens immediately (nothing to flush). The first delivered picture is
 * still a key picture of the new target. */
TEST(EncoderRam, BitrateBeforeFirstFrame) {
    for (const char* codec : {"h264", "hevc", "vp8", "vp9", "av1"}) {
        ucodec_enc_config c{};
        c.codec = codec;
        c.width = 320;
        c.height = 240;
        c.fps = 30;
        c.bitrate = 800000;
        c.low_latency = 1;
        c.prefer_hw = 0;
        c.allow_sw_fallback = 1;
        ucodec_encoder* e = nullptr;
        const ucodec_status st = ucodec_encoder_create(&c, &e);
        if (st != UCODEC_OK) {
            ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
            GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
        }
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 4000000)) << codec;
        YuvFrame yuv;
        yuv.alloc(320, 240);
        PacketSink sink;
        for (int i = 0; i < 10; ++i) {
            fill_textured(&yuv, i);
            ASSERT_EQ(UCODEC_OK,
                      ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                                &sink))
                << codec << " frame " << i;
        }
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink))
            << codec;
        ucodec_encoder_destroy(e);
        ASSERT_FALSE(sink.packets.empty()) << codec;
        EXPECT_EQ(1, sink.packets.front().key) << codec;
        for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts) << codec;
        EXPECT_EQ(10u, decode_sw_stream(codec, sink.packets).size()) << codec;
    }
}

TEST(EncoderRam, BitrateReconfigureSameValueIsNoop) {
    /* Setting the current target is a no-op: no restart, no key frame,
     * no packet disturbance. */
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000, /*low_latency=*/1);
    ASSERT_NE(nullptr, e);
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    for (int i = 0; i < 5; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_bitrate(e, 800000));
    for (int i = 5; i < 10; ++i) {
        fill_textured(&yuv, i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);
    EXPECT_EQ(static_cast<size_t>(10), sink.packets.size());
    std::vector<int64_t> keys = key_pts_of(sink.packets);
    ASSERT_EQ(1u, keys.size());
    EXPECT_EQ(0, keys[0]);
}

TEST(EncoderRam, LowLatencyDtsEqualsPts) {
    /* S7 contract, the other side: low_latency=1 emits no B-frames and
     * delivers dts == pts on every packet (RA legs depend on it). */
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000, /*low_latency=*/1);
    ASSERT_NE(nullptr, e);
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 30, &sink));
    ASSERT_FALSE(sink.packets.empty());
    for (const auto& p : sink.packets) {
        EXPECT_EQ(p.pts, p.dts);
        if (p.pts == 0) { EXPECT_EQ(1, p.key); }
    }
    ucodec_encoder_destroy(e);
}

TEST(EncoderRam, BitrateAffectsOutputSize) {
    ucodec_encoder* hi = make_enc("h264", 640, 480, 8000000);
    ucodec_encoder* lo = make_enc("h264", 640, 480, 150000);
    ASSERT_NE(nullptr, hi);
    ASSERT_NE(nullptr, lo);
    ucodec_test::PacketSink sink_hi, sink_lo;
    ucodec_test::YuvFrame yuv;
    yuv.alloc(640, 480);
    /* Textured content: a flat fill compresses to nothing at any
     * target, so it could not show the rate difference (and low-latency
     * sessions are CBR-shaped since P1-8, which makes an easy
     * undershooting stream look identical at both targets). */
    auto run = [&yuv](ucodec_encoder* e, ucodec_test::PacketSink* sink) {
        for (int i = 0; i < 20; ++i) {
            ucodec_test::fill_textured(&yuv, i);
            EXPECT_EQ(UCODEC_OK,
                      ucodec_encoder_encode_ram(e, &yuv.frame,
                                                ucodec_test::PacketSink::cb,
                                                sink));
        }
        EXPECT_EQ(UCODEC_OK,
                  ucodec_encoder_flush(e, ucodec_test::PacketSink::cb, sink));
    };
    run(hi, &sink_hi);
    run(lo, &sink_lo);
    EXPECT_GT(sink_hi.total_bytes, sink_lo.total_bytes);
    ucodec_encoder_destroy(hi);
    ucodec_encoder_destroy(lo);
}

TEST(EncoderRam, OversizeRejected) {
    ucodec_enc_config c{};
    c.codec = "h264";
    c.width = 10000;
    c.height = 10000;
    c.fps = 30;
    c.bitrate = 1000000;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e));
}

TEST(EncoderRam, Nv12InputAccepted) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000);
    ASSERT_NE(nullptr, e);
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    /* repack the same frame as NV12 */
    std::vector<uint8_t> nv12(static_cast<size_t>(320) * 240 * 3 / 2);
    std::memcpy(nv12.data(), yuv.y.data(), yuv.y.size());
    uint8_t* uv = nv12.data() + yuv.y.size();
    for (size_t i = 0; i < yuv.u.size(); ++i) {
        uv[2 * i] = yuv.u[i];
        uv[2 * i + 1] = yuv.v[i];
    }
    ucodec_frame f{};
    f.data[0] = nv12.data();
    f.data[1] = uv;
    f.linesize[0] = 320;
    f.linesize[1] = 320;
    f.format = UCODEC_FMT_NV12;
    f.width = 320;
    f.height = 240;
    f.pts = 0;
    ucodec_test::PacketSink sink;
    EXPECT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(e, &f, PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);
}

/* ---- P1-3: runtime fallback injection on a software session ----------
 *
 * UCODEC_INJECT_ENCODE_HW_FAIL makes the next N submissions answer
 * HW_FAILED before the impl runs - the shape of a hw session that breaks
 * mid-stream. On a software session there is no second hop: the failure
 * must surface as-is (one lost picture each), the path must stay SW, no
 * fallback marker may appear in the reason, and the session must keep
 * encoding once the injection window is over. This is the honest
 * no-false-positive half of the machine; the hw half (rebuild, forced
 * IDR, no duplicates) lives in the NVENC/VA suites. */
TEST(EncoderRam, InjectHwFailOnSwSessionReportsAndContinues) {
    ::setenv("UCODEC_INJECT_ENCODE_HW_FAIL", "2", 1);

    ucodec_enc_config c{};
    c.codec = "h264";
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = 1;
    c.prefer_hw = 0; /* forced software: nothing to fall back to */
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    int failures = 0;
    for (int i = 0; i < 10; ++i) {
        yuv.fill(i);
        const ucodec_status st = ucodec_encoder_encode_ram(
            e, &yuv.frame, ucodec_test::PacketSink::cb, &sink);
        if (st != UCODEC_OK) {
            EXPECT_EQ(UCODEC_ERR_HW_FAILED, st) << "frame " << i;
            ++failures;
        }
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, ucodec_test::PacketSink::cb,
                                              &sink));

    EXPECT_EQ(2, failures) << "exactly the injected submissions report";
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    const char* why = ucodec_encoder_get_path_reason(e);
    ASSERT_NE(nullptr, why);
    EXPECT_EQ(nullptr, std::strstr(why, "sw fallback"))
        << "no rebuild may be attempted from a software session, got: "
        << why;

    /* Injection window is over; every later frame is delivered and the
     * stream still decodes (the two injected pictures are the only
     * losses, and they were reported). */
    ::unsetenv("UCODEC_INJECT_ENCODE_HW_FAIL");
    std::vector<int64_t> pts;
    for (const auto& p : sink.packets) pts.push_back(p.pts);
    std::sort(pts.begin(), pts.end());
    ASSERT_EQ(8u, pts.size());
    for (size_t i = 0; i < pts.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i + 2), pts[i]);
    for (size_t i = 1; i < sink.packets.size(); ++i)
        EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts);
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);

    const auto frames = decode_sw_stream("h264", sink.packets);
    ASSERT_EQ(8u, frames.size());
    ucodec_encoder_destroy(e);
}

/* ---------------- P1-5: 10-bit encode ---------------- */

namespace {

/* 10-bit PSNR against the synthetic source (peak 1023). */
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

/* 10-bit session on the named codec's software engine (forced-sw; the
 * caller skips when the build has no 10-bit API). */
ucodec_encoder* make_depth10_enc(const char* codec, int w, int h,
                                 int64_t bitrate, int prefer_hw = 0) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = w;
    c.height = h;
    c.fps = 30;
    c.bitrate = bitrate;
    c.low_latency = 1;
    c.prefer_hw = prefer_hw;
    c.allow_sw_fallback = 1;
    c.bit_depth = 10;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK) return nullptr;
    return e;
}

/* 10-bit fidelity floor. The gate proves the 10-bit path (a wrong
 * shift, an interleave/planar mix-up or an 8-bit truncation lands far
 * below 20 dB); it is not a rate-control quality gate. Low-latency
 * sessions are CBR since P1-8, and 10-bit VP9's realtime CBR at
 * 2 Mbps delivers ~31 dB on this synthetic chroma (measured
 * 2026-11-27) - the old 32 dB gate was calibrated on VBR. Rendering
 * the content at higher targets does not help: SVT-AV1 reaches QP 0
 * and plateaus at ~31 dB U, so 30 dB keeps a stable margin on every
 * engine. */
constexpr double kTenBitPsnrFloor = 30.0;

/* Encode `frames` 10-bit frames (YUV420P10, or the P010 face when
 * use_p010), decode the stream through the codec's software decoder and
 * verify count, pts coverage, delivered depth and pixel fidelity
 * against the synthetic source. */
void ten_bit_roundtrip(const char* codec, int frames, bool use_p010) {
    ucodec_encoder* e = make_depth10_enc(codec, 320, 240, 2000000);
    if (!e) GTEST_SKIP() << codec << " 10-bit encoder not in this build";
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e)) << codec;

    ucodec_test::Yuv10Frame yuv;
    yuv.alloc(320, 240);
    ucodec_test::P010Frame p010;
    ucodec_test::PacketSink sink;
    for (int i = 0; i < frames; ++i) {
        yuv.fill(i);
        const ucodec_frame* f = &yuv.frame;
        if (use_p010) {
            p010.from(yuv);
            f = &p010.frame;
        }
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, f,
                                            ucodec_test::PacketSink::cb,
                                            &sink))
            << codec << " frame " << i;
    }
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_flush(e, ucodec_test::PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    ASSERT_FALSE(sink.packets.empty()) << codec;
    EXPECT_EQ(1, sink.packets.front().key) << codec;

    const auto decoded = decode_sw_stream(codec, sink.packets);
    ASSERT_EQ(static_cast<size_t>(frames), decoded.size()) << codec;
    std::vector<int> seen(static_cast<size_t>(frames), 0);
    for (const auto& f : decoded) {
        /* The decoded face proves the depth: a Main10 HEVC / 10-bit AV1
         * stream cannot come back as YUV420P10 from an 8-bit encode. */
        EXPECT_EQ(UCODEC_FMT_YUV420P10, f.format) << codec;
        ASSERT_GE(f.pts, 0) << codec;
        ASSERT_LT(f.pts, frames) << codec;
        yuv.fill(static_cast<int>(f.pts));
        const int cw = 320 / 2, ch = 240 / 2;
        EXPECT_GT(psnr10(f.planes[0].data(), f.linesize[0], yuv.y.data(),
                         320 * 2, 320, 240),
                  kTenBitPsnrFloor)
            << codec << " Y pts " << f.pts;
        EXPECT_GT(psnr10(f.planes[1].data(), f.linesize[1], yuv.u.data(),
                         cw * 2, cw, ch),
                  kTenBitPsnrFloor)
            << codec << " U pts " << f.pts;
        EXPECT_GT(psnr10(f.planes[2].data(), f.linesize[2], yuv.v.data(),
                         cw * 2, cw, ch),
                  kTenBitPsnrFloor)
            << codec << " V pts " << f.pts;
        seen[static_cast<size_t>(f.pts)] = 1;
    }
    for (int i = 0; i < frames; ++i)
        EXPECT_TRUE(seen[static_cast<size_t>(i)])
            << codec << " missing pts " << i;
}

} // namespace

TEST(EncoderRam, HevcTenBitRoundTrip) {
    ten_bit_roundtrip("hevc", 10, /*use_p010=*/false);
}

TEST(EncoderRam, Av1TenBitRoundTrip) {
    ten_bit_roundtrip("av1", 6, /*use_p010=*/false);
}

TEST(EncoderRam, HevcTenBitP010Input) {
    ten_bit_roundtrip("hevc", 6, /*use_p010=*/true);
}

TEST(EncoderRam, Av1TenBitP010Input) {
    ten_bit_roundtrip("av1", 6, /*use_p010=*/true);
}

/* P1-5c: VP9 Profile 2 (10-bit 4:2:0) rides libvpx's high-bit-depth
 * API; the stream decodes back through the vpx decoder as YUV420P10.
 * Builds without CONFIG_VP9_HIGHBITDEPTH self-skip (create UNSUPPORTED). */
TEST(EncoderRam, Vp9TenBitRoundTrip) {
    ten_bit_roundtrip("vp9", 10, /*use_p010=*/false);
}

TEST(EncoderRam, Vp9TenBitP010Input) {
    ten_bit_roundtrip("vp9", 6, /*use_p010=*/true);
}

/* The depth is a session contract: a 10-bit session refuses 8-bit
 * frames instead of upconverting them, and the refusal does not poison
 * the session. */
TEST(EncoderRam, HevcTenBitSessionRefusesEightBitFrames) {
    ucodec_encoder* e = make_depth10_enc("hevc", 320, 240, 2000000);
    if (!e) GTEST_SKIP() << "10-bit hevc encoder not in this build";
    ucodec_test::YuvFrame y8;
    y8.alloc(320, 240);
    y8.fill(0);
    ucodec_test::PacketSink sink;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &y8.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    EXPECT_TRUE(sink.packets.empty());

    ucodec_test::Yuv10Frame y10;
    y10.alloc(320, 240);
    y10.fill(0);
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(e, &y10.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    EXPECT_FALSE(sink.packets.empty());

    ucodec_test::P010Frame p010;
    p010.from(y10);
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(e, &p010.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);
}

TEST(EncoderRam, Av1TenBitSessionRefusesEightBitFrames) {
    ucodec_encoder* e = make_depth10_enc("av1", 320, 240, 2000000);
    if (!e) GTEST_SKIP() << "10-bit av1 encoder not in this build";
    ucodec_test::YuvFrame y8;
    y8.alloc(320, 240);
    y8.fill(0);
    ucodec_test::PacketSink sink;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &y8.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    EXPECT_TRUE(sink.packets.empty());

    ucodec_test::Yuv10Frame y10;
    y10.alloc(320, 240);
    y10.fill(0);
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(e, &y10.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    /* SVT-AV1 keeps its PPCS pipeline: the accepted picture surfaces on
     * flush (x265's zerolatency path emits it immediately). */
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_flush(e, ucodec_test::PacketSink::cb, &sink));
    EXPECT_FALSE(sink.packets.empty());
    ucodec_encoder_destroy(e);
}

/* The historic 8-bit session still refuses 10-bit faces (the E5d
 * decode-only boundary; no silent truncation). */
TEST(EncoderRam, EightBitSessionRefusesTenBitFrames) {
    ucodec_encoder* e = make_enc("hevc", 320, 240, 800000);
    ASSERT_NE(nullptr, e);
    ucodec_test::Yuv10Frame y10;
    y10.alloc(320, 240);
    y10.fill(0);
    ucodec_test::P010Frame p010;
    p010.from(y10);
    ucodec_test::PacketSink sink;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &y10.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_encode_ram(e, &p010.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    EXPECT_TRUE(sink.packets.empty());
    ucodec_encoder_destroy(e);
}

/* h264/vp8 10-bit are outside the contract (no engine serves them):
 * create answers UNSUPPORTED, not a path failure. vp9/hevc/av1 10-bit
 * are served (P1-5a/b/c and the hardware legs) and have their own
 * round-trip gates. */
TEST(EncoderRam, TenBitUnsupportedCodecsRefuseAtCreate) {
    for (const char* codec : {"h264", "vp8"}) {
        ucodec_enc_config c{};
        c.codec = codec;
        c.width = 320;
        c.height = 240;
        c.fps = 30;
        c.bitrate = 800000;
        c.low_latency = 1;
        c.prefer_hw = 0;
        c.allow_sw_fallback = 1;
        c.bit_depth = 10;
        ucodec_encoder* e = nullptr;
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
                  ucodec_encoder_create(&c, &e))
            << codec;
        EXPECT_EQ(nullptr, e) << codec;
    }
}

TEST(EncoderRam, InvalidBitDepthRejected) {
    for (int depth : {1, 9, 12}) {
        ucodec_enc_config c{};
        c.codec = "hevc";
        c.width = 320;
        c.height = 240;
        c.fps = 30;
        c.bitrate = 800000;
        c.low_latency = 1;
        c.prefer_hw = 0;
        c.allow_sw_fallback = 1;
        c.bit_depth = depth;
        ucodec_encoder* e = nullptr;
        EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_create(&c, &e))
            << depth;
        EXPECT_EQ(nullptr, e) << depth;
    }
}

/* P1-1 stays intact at 10-bit: the requested picture is the IDR and the
 * stream still decodes every frame. */
TEST(EncoderRam, HevcTenBitKeyframeRequest) {
    ucodec_encoder* e = make_depth10_enc("hevc", 320, 240, 2000000);
    if (!e) GTEST_SKIP() << "10-bit hevc encoder not in this build";
    constexpr int kWarmup = 5;
    constexpr int kAfter = 5;
    ucodec_test::Yuv10Frame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    for (int i = 0; i < kWarmup; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame,
                                            ucodec_test::PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_request_keyframe(e));
    for (int i = kWarmup; i < kWarmup + kAfter; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame,
                                            ucodec_test::PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_flush(e, ucodec_test::PacketSink::cb, &sink));
    ucodec_encoder_destroy(e);

    int keys = 0;
    for (const auto& p : sink.packets) {
        if (p.pts < kWarmup) continue;
        keys += p.key;
        if (p.key) {
            EXPECT_EQ(kWarmup, p.pts);
        }
    }
    EXPECT_EQ(1, keys);
    const auto frames = decode_sw_stream("hevc", sink.packets);
    ASSERT_EQ(static_cast<size_t>(kWarmup + kAfter), frames.size());
    for (const auto& f : frames) EXPECT_EQ(UCODEC_FMT_YUV420P10, f.format);
}

/* prefer_hw=1 must produce a working 10-bit session whichever slot
 * serves it: VAAPI Main10 / NVENC Main10 where the machine has one,
 * the software tail otherwise. The engine-specific round trips live in
 * `va_direct`/`nvenc`; this gate only pins the selection contract
 * (never a silent 8-bit session, never a path failure). */
TEST(EncoderRam, TenBitCreateWithPreferHw) {
    ucodec_encoder* e = make_depth10_enc("hevc", 320, 240, 2000000,
                                         /*prefer_hw=*/1);
    if (!e) GTEST_SKIP() << "10-bit hevc encoder not in this build";
    const ucodec_path path = ucodec_encoder_get_path(e);
    EXPECT_TRUE(path == UCODEC_PATH_SW || path == UCODEC_PATH_VAAPI ||
                path == UCODEC_PATH_NVENC)
        << ucodec_encoder_get_path_reason(e);
    ucodec_test::Yuv10Frame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    yuv.fill(0);
    EXPECT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(e, &yuv.frame,
                                        ucodec_test::PacketSink::cb, &sink));
    EXPECT_FALSE(sink.packets.empty());
    ucodec_encoder_destroy(e);
}

/* ---------------- P1-7: software-encoder tuning ---------------- */

/* A tuning accepted before the first picture must shape a working
 * recording session: the stream still decodes frame-exact, so the
 * knobs only changed the encoder configuration, not the contract. */
TEST(EncoderRam, SwTuningAppliesBeforeFirstFrame) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t{};
    t.fields = UCODEC_SW_TUNING_PRESET | UCODEC_SW_TUNING_THREADS |
               UCODEC_SW_TUNING_LOOKAHEAD | UCODEC_SW_TUNING_BFRAMES |
               UCODEC_SW_TUNING_VBV;
    t.preset = "ultrafast";
    t.threads = 2;
    t.lookahead = 0;
    t.bframes = 0;
    t.vbv_ms = 500;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 20, &sink));
    ASSERT_FALSE(sink.packets.empty());
    EXPECT_EQ(20u, decode_sw_stream("h264", sink.packets).size());
    ucodec_encoder_destroy(e);
}

/* A refused preset changes nothing: the session keeps its previous
 * shape and the next (valid) tuning still applies. */
TEST(EncoderRam, SwTuningRefusedPresetChangesNothing) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning bad{};
    bad.fields = UCODEC_SW_TUNING_PRESET;
    bad.preset = "no-such-preset";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &bad));

    ucodec_sw_tuning good{};
    good.fields = UCODEC_SW_TUNING_PRESET | UCODEC_SW_TUNING_THREADS |
                  UCODEC_SW_TUNING_LOOKAHEAD | UCODEC_SW_TUNING_BFRAMES;
    good.preset = "veryfast";
    good.threads = 2;
    good.lookahead = 5;
    good.bframes = 2;
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &good));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 20, &sink));
    EXPECT_EQ(20u, decode_sw_stream("h264", sink.packets).size());
    ucodec_encoder_destroy(e);
}

/* Tuning is an open property: after a picture was accepted the
 * configuration can no longer change, and the call must say so. */
TEST(EncoderRam, SwTuningAfterFirstFrameRejected) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    yuv.fill(0);
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                   PacketSink::cb, &sink));
    ucodec_sw_tuning t{};
    t.fields = UCODEC_SW_TUNING_THREADS;
    t.threads = 2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_encoder_destroy(e);
}

/* The low-latency contract (no B-frames, dts == pts) cannot be tuned
 * away; thread-only tuning stays legal. */
TEST(EncoderRam, SwTuningLowLatencyRefusesBuffering) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000,
                                 /*low_latency=*/1);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning buffered{};
    buffered.fields = UCODEC_SW_TUNING_LOOKAHEAD;
    buffered.lookahead = 5;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(e, &buffered));
    buffered.fields = UCODEC_SW_TUNING_BFRAMES;
    buffered.lookahead = 0;
    buffered.bframes = 2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(e, &buffered));

    ucodec_sw_tuning threads_only{};
    threads_only.fields = UCODEC_SW_TUNING_THREADS;
    threads_only.threads = 2;
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &threads_only));
    ucodec_encoder_destroy(e);
}

TEST(EncoderRam, SwTuningOutOfRangeRejected) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(e, nullptr));

    ucodec_sw_tuning t{};
    t.fields = UCODEC_SW_TUNING_THREADS;
    t.threads = -1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.threads = 257;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.fields = UCODEC_SW_TUNING_LOOKAHEAD;
    t.threads = 0;
    t.lookahead = -2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.lookahead = 251;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.lookahead = -1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.fields = UCODEC_SW_TUNING_BFRAMES;
    t.lookahead = 0;
    t.bframes = -2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.bframes = 17;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.bframes = -1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.fields = UCODEC_SW_TUNING_PRESET;
    t.bframes = 0;
    t.preset = "";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.preset = nullptr;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    /* P1-8: the VBV duration is a real request, 1..10000 ms. */
    t = ucodec_sw_tuning{};
    t.fields = UCODEC_SW_TUNING_VBV;
    t.vbv_ms = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.vbv_ms = -1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t.vbv_ms = 10001;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_encoder_destroy(e);
}

/* The fields mask is the whole contract: a member that carries a value
 * without its bit is a caller mistake and fails loud (silently ignoring
 * it would tune something other than what the caller wrote); a
 * zero-initialised struct asks for nothing and keeps the session as it
 * is. */
TEST(EncoderRam, SwTuningFieldsMaskIsExplicit) {
    ucodec_encoder* e = make_enc("h264", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning none{};
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &none));

    ucodec_sw_tuning t{};
    t.threads = 2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t = ucodec_sw_tuning{};
    t.preset = "ultrafast";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t = ucodec_sw_tuning{};
    t.bframes = 2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t = ucodec_sw_tuning{};
    t.vbv_ms = 500; /* P1-8: value without UCODEC_SW_TUNING_VBV */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t = ucodec_sw_tuning{};
    t.fields = 1u << 7; /* unknown bit */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 6, &sink));
    EXPECT_EQ(6u, decode_sw_stream("h264", sink.packets).size());
    ucodec_encoder_destroy(e);
}

/* x265 opens eagerly at create, so its setter has to rebuild the
 * parameter object and reopen the session; the stream must stay
 * frame-exact. */
TEST(EncoderRam, SwTuningHevcRecordingApplies) {
    ucodec_encoder* e = make_enc("hevc", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t{};
    t.fields = UCODEC_SW_TUNING_PRESET | UCODEC_SW_TUNING_THREADS |
               UCODEC_SW_TUNING_LOOKAHEAD | UCODEC_SW_TUNING_BFRAMES;
    t.preset = "faster";
    t.threads = 2;
    t.lookahead = 5;
    t.bframes = 2;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 20, &sink));
    ASSERT_FALSE(sink.packets.empty());
    EXPECT_EQ(20u, decode_sw_stream("hevc", sink.packets).size());
    ucodec_encoder_destroy(e);
}

/* Recording defaults are memory-bounded: 720p must stay far below the
 * old unbounded frame-pool shape. The gate is deliberately loose (the
 * 4K fix took the pool from ~2.96 GB to <1 GB; 720p is a fraction of
 * that) so CI noise and allocator differences cannot flake it. */
TEST(EncoderRam, RecordingProfilePoolIsBounded) {
    const long before = rss_kb();
    ASSERT_GE(before, 0);
    ucodec_encoder* e = make_enc("h264", 1280, 720, 4000000,
                                 /*low_latency=*/0);
    if (!e) GTEST_SKIP() << "h264 SW encoder not in build";
    ucodec_test::YuvFrame yuv;
    yuv.alloc(1280, 720);
    long long bytes = 0;
    for (int i = 0; i < 120; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, count_bytes, &bytes));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, count_bytes, &bytes));
    const long after = rss_kb();
    ucodec_encoder_destroy(e);
    EXPECT_GT(bytes, 0);
#if defined(UCODEC_TEST_ASAN)
    (void)after;
    GTEST_LOG_(INFO) << "pool gate is release-only (ASan quarantine)";
#else
    EXPECT_LE(after - before, 256 * 1024)
        << "720p recording session pool grew " << (after - before)
        << " kB - the bounded recording profile regressed";
#endif
}

/* ---- P1-7: thread budgets on x265 / SVT-AV1 / libvpx ---------------- */

/* x265 records its live option set in the user-data SEI of every key
 * picture ("... frame-threads=4 wpp ..."), which makes the effective
 * frame-thread count readable from the stream itself. */
static std::string x265_sei_option(const std::vector<ucodec_test::Packet>& packets,
                                   const char* key) {
    std::string blob;
    for (const auto& p : packets)
        blob.append(reinterpret_cast<const char*>(p.bytes.data()),
                    p.bytes.size());
    const std::string tag = std::string(" ") + key + "=";
    const size_t at = blob.find(tag);
    if (at == std::string::npos) return {};
    const size_t start = at + tag.size();
    const size_t end = blob.find_first_of(" \r\n", start);
    return blob.substr(start, end == std::string::npos ? end : end - start);
}

/* Base for a tuning that requests nothing; each test fills the member
 * and sets its UCODEC_SW_TUNING_* bit. A zero-initialised struct is the
 * same thing now that fields selects the request. */
static ucodec_sw_tuning default_tuning() {
    return ucodec_sw_tuning{};
}

/* Low latency promises one packet per submitted picture. x265 frame
 * threads pipeline pictures (a budget of 2 delivered 0 of 240 pictures
 * in their own call), so anything above 1 is refused whole; 1 is the
 * profile's own shape and keeps the contract. */
TEST(EncoderRam, HevcLowLatencyRefusesFrameThreadsAboveOne) {
    ucodec_encoder* e = make_enc("hevc", 320, 240, 800000,
                                 /*low_latency=*/1);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning pipelined = default_tuning();
    pipelined.fields = UCODEC_SW_TUNING_THREADS;
    pipelined.threads = 2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(e, &pipelined));
    pipelined.threads = 64;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(e, &pipelined));

    ucodec_sw_tuning single = default_tuning();
    single.fields = UCODEC_SW_TUNING_THREADS;
    single.threads = 1;
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &single));
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    for (int i = 0; i < 10; ++i) {
        sink.clear();
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                            &sink));
        EXPECT_GE(sink.packets.size(), 1u)
            << "frame " << i << " must be delivered in its own call";
        for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts);
    }
    ucodec_encoder_destroy(e);
}

/* The budget is an upper bound. x265 cannot open more than
 * X265_MAX_FRAME_THREADS (16): its encoder_open() fails above that, and
 * the first shape of the setter closed the working encoder before the
 * failure, leaving a session that failed every encode. */
TEST(EncoderRam, HevcThreadBudgetIsCappedAtTheEngineMaximum) {
    ucodec_encoder* e = make_enc("hevc", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t = default_tuning();
    t.fields = UCODEC_SW_TUNING_THREADS;
    t.threads = 200;
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 6, &sink));
    EXPECT_EQ("16", x265_sei_option(sink.packets, "frame-threads"));
    EXPECT_EQ(6u, decode_sw_stream("hevc", sink.packets).size());
    ucodec_encoder_destroy(e);
}

/* Recording leaves the frame-thread count to x265's automatic choice
 * capped by the frame-pool budget (at most 8); an explicit budget is
 * honoured exactly. Either way the stream stays frame-exact. */
TEST(EncoderRam, HevcRecordingFrameThreadsFollowTheBudget) {
    ucodec_encoder* e = make_enc("hevc", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 6, &sink));
    const int automatic =
        std::atoi(x265_sei_option(sink.packets, "frame-threads").c_str());
    EXPECT_GE(automatic, 1);
    EXPECT_LE(automatic, 8) << "recording frame threads exceed the budget";
    /* x265 documents its automatic choice as 2..6 by CPU core count (4 on
     * a 16-core machine): the recording default must not stay at the old
     * single frame thread. */
    if (std::thread::hardware_concurrency() >= 8) {
        EXPECT_GE(automatic, 2) << "recording must use x265's automatic "
                                   "frame-thread count";
    }
    EXPECT_EQ(6u, decode_sw_stream("hevc", sink.packets).size());
    ucodec_encoder_destroy(e);

    ucodec_encoder* explicit_budget = make_enc("hevc", 320, 240, 800000,
                                               /*low_latency=*/0);
    ASSERT_NE(nullptr, explicit_budget);
    ucodec_sw_tuning t = default_tuning();
    t.fields = UCODEC_SW_TUNING_THREADS;
    t.threads = 2;
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_set_sw_tuning(explicit_budget, &t));
    ucodec_test::PacketSink two;
    ASSERT_EQ(UCODEC_OK, encode_n(explicit_budget, &yuv, 6, &two));
    EXPECT_EQ("2", x265_sei_option(two.packets, "frame-threads"));
    EXPECT_EQ(6u, decode_sw_stream("hevc", two.packets).size());
    ucodec_encoder_destroy(explicit_budget);
}

/* SVT-AV1 opens its thread groups at create, so its logical-processor
 * count is visible as OS threads: 4 logical processors run ~170 threads
 * at 320x240, 16 run ~350 (the encoder spawns one group per picture
 * row band on top of the look-ahead and rate-control pools). The
 * recording default is bounded (kSvtRecordingMaxLogicalProcessors = 4):
 * it must run on strictly fewer threads than an explicit 16. A machine
 * with only 4 logical processors cannot show the difference (SVT clips
 * the explicit 16 to the same 4), so skip the comparison there. */
static int available_logical_cpus() {
#if defined(__linux__)
    cpu_set_t set;
    if (::sched_getaffinity(0, sizeof(set), &set) == 0)
        return CPU_COUNT(&set);
#endif
    const unsigned hw = std::thread::hardware_concurrency();
    return hw ? static_cast<int>(hw) : 1;
}

TEST(EncoderRam, Av1RecordingLogicalProcessorsAreBounded) {
    const int cpus = available_logical_cpus();
    if (cpus <= 4)
        GTEST_SKIP() << "recording cap (4 logical processors) is not "
                        "observable on "
                     << cpus << " CPUs";
    const int base = task_count();
    ASSERT_GE(base, 1);
    ucodec_encoder* bounded = make_enc("av1", 320, 240, 800000,
                                       /*low_latency=*/0);
    ASSERT_NE(nullptr, bounded);
    const int bounded_tasks = task_count();
    EXPECT_GT(bounded_tasks, base) << "SVT-AV1 opens its pools at create";
    ucodec_encoder_destroy(bounded);
    ASSERT_TRUE(wait_for_task_count(base));

    ucodec_encoder* sixteen = make_enc("av1", 320, 240, 800000,
                                       /*low_latency=*/0);
    ASSERT_NE(nullptr, sixteen);
    ucodec_sw_tuning t = default_tuning();
    t.fields = UCODEC_SW_TUNING_THREADS;
    t.threads = 16;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(sixteen, &t));
    const int sixteen_tasks = task_count();
    ucodec_encoder_destroy(sixteen);
    EXPECT_LT(bounded_tasks, sixteen_tasks)
        << "recording default " << bounded_tasks << " threads vs "
        << sixteen_tasks << " with an explicit 16";
}

/* SVT-AV1: preset (enc_mode) and threads (logical processors) are its
 * real knobs; the frame-exact round trips prove the reopened session
 * encodes on both profiles. */
TEST(EncoderRam, Av1TuningPresetAndThreadsApply) {
    ucodec_encoder* e = make_enc("av1", 320, 240, 800000,
                                 /*low_latency=*/1);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET | UCODEC_SW_TUNING_THREADS;
    t.preset = "12";
    t.threads = 1;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 10, &sink));
    EXPECT_EQ(10u, decode_sw_stream("av1", sink.packets).size());
    ucodec_encoder_destroy(e);

    ucodec_encoder* rec = make_enc("av1", 320, 240, 800000,
                                   /*low_latency=*/0);
    ASSERT_NE(nullptr, rec);
    ucodec_sw_tuning recording = default_tuning();
    recording.fields = UCODEC_SW_TUNING_THREADS;
    recording.threads = 2;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(rec, &recording));
    ucodec_test::PacketSink rec_sink;
    ASSERT_EQ(UCODEC_OK, encode_n(rec, &yuv, 10, &rec_sink));
    EXPECT_EQ(10u, decode_sw_stream("av1", rec_sink.packets).size());
    ucodec_encoder_destroy(rec);
}

/* SVT-AV1 has no lookahead or B-frame knob: its GOP shape is fixed by
 * pred_structure/hierarchical_levels and a short look_ahead_distance
 * changes the encode shape (see the engine comment). A recording session
 * asking for either is refused whole; unknown presets are INVALID_ARG;
 * the session stays usable after every refusal. */
TEST(EncoderRam, Av1TuningRefusesLookaheadAndBframes) {
    ucodec_encoder* e = make_enc("av1", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t = default_tuning();
    t.fields = UCODEC_SW_TUNING_LOOKAHEAD;
    t.lookahead = 0;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_set_sw_tuning(e, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_BFRAMES;
    t.bframes = 0;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_set_sw_tuning(e, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_BFRAMES;
    t.bframes = 2;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_set_sw_tuning(e, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET;
    t.preset = "14";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(e, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET;
    t.preset = "fast";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(e, &t));

    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_THREADS;
    t.threads = 1;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 6, &sink));
    EXPECT_EQ(6u, decode_sw_stream("av1", sink.packets).size());
    ucodec_encoder_destroy(e);

    /* A low-latency session already encodes without lookahead or B
     * pictures: asking for 0 there is vacuous, not a missing knob. */
    ucodec_encoder* ll = make_enc("av1", 320, 240, 800000,
                                  /*low_latency=*/1);
    ASSERT_NE(nullptr, ll);
    ucodec_sw_tuning none{};
    none.fields = UCODEC_SW_TUNING_LOOKAHEAD | UCODEC_SW_TUNING_BFRAMES;
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(ll, &none));
    ucodec_encoder_destroy(ll);
}

/* libvpx VP8: the same preset/journal vocabulary as VP9 (cpu-used 0..8),
 * no B-frames, and a low-latency thread budget still delivers one
 * packet per submitted picture. */
TEST(EncoderRam, Vp8TuningRefusesBframesAndKeepsPerFrameDelivery) {
    ucodec_encoder* e = make_enc("vp8", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t = default_tuning();
    t.fields = UCODEC_SW_TUNING_BFRAMES;
    t.bframes = 2;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, ucodec_encoder_set_sw_tuning(e, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET;
    t.preset = "9";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_sw_tuning(e, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET;
    t.preset = "8";
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 8, &sink));
    EXPECT_EQ(8u, decode_sw_stream("vp8", sink.packets).size());
    ucodec_encoder_destroy(e);

    /* The low-latency profile keeps one packet per submitted picture even
     * with a thread budget (VP8's encoder threads do not delay frames). */
    ucodec_encoder* ll = make_enc("vp8", 320, 240, 800000,
                                  /*low_latency=*/1);
    ASSERT_NE(nullptr, ll);
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_THREADS;
    t.threads = 2;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(ll, &t));
    ucodec_test::PacketSink per_frame;
    for (int i = 0; i < 8; ++i) {
        per_frame.clear();
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(ll, &yuv.frame,
                                                       PacketSink::cb,
                                                       &per_frame));
        EXPECT_GE(per_frame.packets.size(), 1u)
            << "frame " << i << " must be delivered in its own call";
    }
    ucodec_encoder_destroy(ll);
}

/* libvpx VP9: preset (cpu-used), threads and lookahead apply on the
 * recording profile; VP9 has no consecutive-B-frame knob; a low-latency
 * thread budget keeps one packet per submitted picture. */
TEST(EncoderRam, Vp9TuningPresetThreadsAndLookaheadApply) {
    ucodec_encoder* e = make_enc("vp9", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET | UCODEC_SW_TUNING_THREADS |
               UCODEC_SW_TUNING_LOOKAHEAD;
    t.preset = "7";
    t.threads = 2;
    t.lookahead = 5;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 20, &sink));
    EXPECT_EQ(20u, decode_sw_stream("vp9", sink.packets).size());
    ucodec_encoder_destroy(e);

    ucodec_encoder* tuned = make_enc("vp9", 320, 240, 800000,
                                     /*low_latency=*/0);
    ASSERT_NE(nullptr, tuned);
    /* A positive B-frame count is a knob libvpx does not have; unknown
     * presets are INVALID_ARG. Every refusal leaves the session intact
     * (the refusals come first: tuning is an open property). */
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_BFRAMES;
    t.bframes = 2;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_set_sw_tuning(tuned, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET;
    t.preset = "9";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(tuned, &t));
    t = default_tuning();
    t.fields = UCODEC_SW_TUNING_PRESET;
    t.preset = "-1";
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_sw_tuning(tuned, &t));
    /* VP9 never reorders: 0 B-frames is vacuously true, and 0 lookahead
     * is a real knob here (no alt-ref, nothing held back): the recording
     * session then delivers every picture in its own call, like the
     * low-latency profile. */
    t = ucodec_sw_tuning{};
    t.fields = UCODEC_SW_TUNING_THREADS | UCODEC_SW_TUNING_LOOKAHEAD;
    t.threads = 2;
    t.lookahead = 0;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(tuned, &t));
    ucodec_test::PacketSink no_lookahead;
    for (int i = 0; i < 8; ++i) {
        const size_t before = no_lookahead.packets.size();
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(tuned, &yuv.frame,
                                                       PacketSink::cb,
                                                       &no_lookahead));
        EXPECT_GT(no_lookahead.packets.size(), before)
            << "lookahead 0: picture " << i << " must not be held back";
    }
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_flush(tuned, PacketSink::cb, &no_lookahead));
    EXPECT_EQ(8u, decode_sw_stream("vp9", no_lookahead.packets).size());
    ucodec_encoder_destroy(tuned);

    ucodec_encoder* ll = make_enc("vp9", 320, 240, 800000,
                                  /*low_latency=*/1);
    ASSERT_NE(nullptr, ll);
    ucodec_sw_tuning threads = default_tuning();
    threads.fields = UCODEC_SW_TUNING_THREADS;
    threads.threads = 2;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(ll, &threads));
    ucodec_test::PacketSink per_frame;
    for (int i = 0; i < 8; ++i) {
        per_frame.clear();
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(ll, &yuv.frame,
                                                        PacketSink::cb,
                                                        &per_frame));
        EXPECT_GE(per_frame.packets.size(), 1u)
            << "frame " << i << " must be delivered in its own call";
    }
    ucodec_encoder_destroy(ll);
}

/* ---------------- P1-8: software rate control (CBR/VBV) ---------------- */

namespace {

/* 60 s at 30 fps: long enough for the rate-control loops to converge
 * and for a one-second window to mean something. The first second is
 * warmup (the initial IDR and the VBV fill are not steady state). */
constexpr int kRateFps = 30;
constexpr int kRateSeconds = 60;
constexpr int kRateFrames = kRateFps * kRateSeconds;
constexpr int64_t kRateTarget = 800000;

struct RateWindow {
    double avg_kbps = 0.0;
    double peak_kbps = 0.0;
    double low_kbps = 0.0;
};

/* Rate statistics over the packets, one-second windows aligned to pts
 * (low-latency sessions deliver dts == pts, so this is the wall-clock
 * window a transport would see). */
RateWindow rate_window(const std::vector<ucodec_test::Packet>& packets) {
    RateWindow w;
    long long total = 0;
    for (const auto& p : packets)
        total += static_cast<long long>(p.bytes.size());
    w.avg_kbps = total * 8.0 / kRateSeconds / 1000.0;
    w.peak_kbps = 0.0;
    w.low_kbps = 1e18;
    for (int s = 1; s + 1 <= kRateSeconds; ++s) {
        long long sum = 0;
        for (const auto& p : packets)
            if (p.pts >= static_cast<int64_t>(s) * kRateFps &&
                p.pts < static_cast<int64_t>(s + 1) * kRateFps)
                sum += static_cast<long long>(p.bytes.size());
        const double kbps = sum * 8.0 / 1000.0;
        w.peak_kbps = std::max(w.peak_kbps, kbps);
        w.low_kbps = std::min(w.low_kbps, kbps);
    }
    return w;
}

/* A low-latency session is CBR (P1-8): the 60-second average stays
 * within 15 % of the target, no one-second window exceeds 1.6x
 * (peak) or falls below 0.6x (starvation), every submitted picture is
 * delivered exactly once with dts == pts, and the stream decodes
 * frame-exact. Without the VBV (plain VBR/ABR) the same content
 * overshoots by ~50 % on the weaker engines (measured 2026-11-27:
 * vp9 1221 kbps at an 800 kbps target), which is the regression this
 * pins; the thresholds carry the cross-machine thread-count variation
 * (SVT/libvpx own thread counts, x264 sliced threads). */
void rate_control_cbr_60s(const char* codec) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = kRateFps;
    c.bitrate = kRateTarget;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    const ucodec_status st = ucodec_encoder_create(&c, &e);
    if (st != UCODEC_OK) {
        ASSERT_EQ(UCODEC_ERR_SW_FAILED, st) << codec;
        GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
    }
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e)) << codec;

    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    /* SVT-AV1's PPCS pipeline may deliver a picture in a later call
     * (P1-1); the other three deliver every picture in its own call. */
    const bool in_call = std::strcmp(codec, "av1") != 0;
    for (int i = 0; i < kRateFrames; ++i) {
        ucodec_test::fill_blocks(&yuv, i);
        const size_t before = sink.packets.size();
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                       PacketSink::cb, &sink))
            << codec << " frame " << i;
        if (in_call) {
            ASSERT_EQ(before + 1, sink.packets.size())
                << codec << " frame " << i
                << " was not delivered in its own call";
        }
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink))
        << codec;
    ucodec_encoder_destroy(e);

    ASSERT_EQ(static_cast<size_t>(kRateFrames), sink.packets.size())
        << codec;
    for (const auto& p : sink.packets) EXPECT_EQ(p.pts, p.dts) << codec;
    std::vector<int64_t> pts;
    pts.reserve(sink.packets.size());
    for (const auto& p : sink.packets) pts.push_back(p.pts);
    std::sort(pts.begin(), pts.end());
    for (int64_t i = 0; i < kRateFrames; ++i)
        ASSERT_EQ(i, pts[static_cast<size_t>(i)]) << codec;

    const RateWindow w = rate_window(sink.packets);
    EXPECT_NEAR(w.avg_kbps, kRateTarget / 1000.0,
                0.15 * kRateTarget / 1000.0)
        << codec << " 60 s average";
    EXPECT_LE(w.peak_kbps, 1.6 * kRateTarget / 1000.0)
        << codec << " peak one-second window";
    EXPECT_GE(w.low_kbps, 0.6 * kRateTarget / 1000.0)
        << codec << " starved one-second window";

    const auto frames = decode_sw_stream(codec, sink.packets);
    ASSERT_EQ(static_cast<size_t>(kRateFrames), frames.size()) << codec;
}

} // namespace

TEST(EncoderRam, RateControlCbrSixtySecondsH264) {
    rate_control_cbr_60s("h264");
}
TEST(EncoderRam, RateControlCbrSixtySecondsHevc) {
    rate_control_cbr_60s("hevc");
}
TEST(EncoderRam, RateControlCbrSixtySecondsVp9) {
    rate_control_cbr_60s("vp9");
}
TEST(EncoderRam, RateControlCbrSixtySecondsAv1) {
    rate_control_cbr_60s("av1");
}

/* Recording sessions keep their VBR/ABR shape; a vbv_ms request adds a
 * bounded buffer there. Ten seconds at 2 Mbps with a 500 ms buffer:
 * the average tracks the target, dts stays monotonic through the
 * reorder window and every picture decodes. */
TEST(EncoderRam, RateControlRecordingVbv) {
    for (const char* codec : {"h264", "hevc", "vp9"}) {
        ucodec_enc_config c{};
        c.codec = codec;
        c.width = 320;
        c.height = 240;
        c.fps = kRateFps;
        c.bitrate = 2000000;
        c.low_latency = 0;
        c.prefer_hw = 0;
        c.allow_sw_fallback = 1;
        ucodec_encoder* e = nullptr;
        if (ucodec_encoder_create(&c, &e) != UCODEC_OK) {
            GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
        }
        ucodec_sw_tuning t{};
        t.fields = UCODEC_SW_TUNING_VBV;
        t.vbv_ms = 500;
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_set_sw_tuning(e, &t)) << codec;

        constexpr int kFrames = 10 * kRateFps;
        ucodec_test::YuvFrame yuv;
        yuv.alloc(320, 240);
        ucodec_test::PacketSink sink;
        for (int i = 0; i < kFrames; ++i) {
            ucodec_test::fill_blocks(&yuv, i);
            ASSERT_EQ(UCODEC_OK,
                      ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                                &sink))
                << codec << " frame " << i;
        }
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink))
            << codec;
        ucodec_encoder_destroy(e);

        ASSERT_EQ(static_cast<size_t>(kFrames), sink.packets.size())
            << codec;
        for (size_t i = 1; i < sink.packets.size(); ++i)
            EXPECT_LT(sink.packets[i - 1].dts, sink.packets[i].dts)
                << codec << " packet " << i;
        long long total = 0;
        for (const auto& p : sink.packets) total += p.bytes.size();
        const double kbps = total * 8.0 / (kFrames / kRateFps) / 1000.0;
        EXPECT_NEAR(kbps, 2000.0, 0.3 * 2000.0) << codec;
        EXPECT_EQ(static_cast<size_t>(kFrames),
                  decode_sw_stream(codec, sink.packets).size())
            << codec;
    }
}

/* SVT-AV1 1.7 has no VBV buffer knob (vbv_bufsize was removed in
 * 1.5.0): the request is refused whole and the session still encodes -
 * never silently ignored. */
TEST(EncoderRam, Av1VbvTuningRefusedHonestly) {
    ucodec_encoder* e = make_enc("av1", 320, 240, 800000,
                                 /*low_latency=*/0);
    ASSERT_NE(nullptr, e);
    ucodec_sw_tuning t{};
    t.fields = UCODEC_SW_TUNING_VBV;
    t.vbv_ms = 500;
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, ucodec_encoder_set_sw_tuning(e, &t));
    ucodec_test::YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    ASSERT_EQ(UCODEC_OK, encode_n(e, &yuv, 10, &sink));
    EXPECT_EQ(10u, decode_sw_stream("av1", sink.packets).size());
    ucodec_encoder_destroy(e);
}

/* A complexity swing (noise seconds interleaved with gradient seconds)
 * is where the rate-control shape becomes observable: the average must
 * stay near the target through the swing. libvpx's plain VBR overshoots
 * to ~1090 kbps at an 800 kbps target on this content (measured
 * 2026-11-27, 60 s) while VPX_CBR holds ~845; SVT-AV1 and x264/x265
 * already track the target in either shape, their CBR structure is
 * pinned by the bucket gate below. */
TEST(EncoderRam, RateControlSwingAverage) {
    constexpr int kSeconds = 20;
    constexpr int kFrames = kRateFps * kSeconds;
    for (const char* codec : {"h264", "hevc", "vp9", "av1"}) {
        ucodec_enc_config c{};
        c.codec = codec;
        c.width = 320;
        c.height = 240;
        c.fps = kRateFps;
        c.bitrate = kRateTarget;
        c.low_latency = 1;
        c.prefer_hw = 0;
        c.allow_sw_fallback = 1;
        ucodec_encoder* e = nullptr;
        if (ucodec_encoder_create(&c, &e) != UCODEC_OK) {
            GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
        }
        ucodec_test::YuvFrame yuv;
        yuv.alloc(320, 240);
        ucodec_test::PacketSink sink;
        for (int i = 0; i < kFrames; ++i) {
            ucodec_test::fill_swing(&yuv, i);
            ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                           PacketSink::cb,
                                                           &sink))
                << codec << " frame " << i;
        }
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink))
            << codec;
        ucodec_encoder_destroy(e);

        ASSERT_EQ(static_cast<size_t>(kFrames), sink.packets.size())
            << codec;
        long long total = 0;
        for (const auto& p : sink.packets) total += p.bytes.size();
        const double kbps = total * 8.0 / kSeconds / 1000.0;
        EXPECT_NEAR(kbps, kRateTarget / 1000.0,
                    0.2 * kRateTarget / 1000.0)
            << codec << " swing average";
    }
}

namespace {

/* Minimum occupancy of the 1 s / 90 % leaky decoder bucket the CBR
 * engines model (x264 i_vbv_buffer_size + f_vbv_buffer_init, x265
 * rc.vbvBufferSize + vbvBufferInit): the bucket fills at the target
 * rate every frame period and drains by the frame's bits. Negative =
 * the decoder would have starved. */
double vbv_min_occupancy_kbits(
    const std::vector<ucodec_test::Packet>& packets) {
    const double buffer = static_cast<double>(kRateTarget); /* 1 s, bits */
    double occupancy = 0.9 * buffer;
    double low = occupancy;
    for (const auto& p : packets) {
        occupancy = std::min(buffer,
                             occupancy + static_cast<double>(kRateTarget) /
                                             kRateFps);
        occupancy -= static_cast<double>(p.bytes.size()) * 8.0;
        low = std::min(low, occupancy);
    }
    return low / 1000.0;
}

} // namespace

/* The CBR shape's own contract: the decoder bucket never underflows on
 * the swing content. Plain ABR (no VBV) underflows on the hard seconds
 * - 1019 frames (x264) and 131 frames (x265) over 60 s, minimum
 * occupancy -0.84 s / -0.28 s (measured 2026-11-27) - while the shipped
 * CBR sessions stay >= +0.15 s. A VBV that is not actually applied
 * fails here even though the average rate still looks right. */
TEST(EncoderRam, RateControlVbvHoldsDecoderBuffer) {
    constexpr int kSeconds = 10;
    constexpr int kFrames = kRateFps * kSeconds;
    for (const char* codec : {"h264", "hevc"}) {
        ucodec_enc_config c{};
        c.codec = codec;
        c.width = 320;
        c.height = 240;
        c.fps = kRateFps;
        c.bitrate = kRateTarget;
        c.low_latency = 1;
        c.prefer_hw = 0;
        c.allow_sw_fallback = 1;
        ucodec_encoder* e = nullptr;
        if (ucodec_encoder_create(&c, &e) != UCODEC_OK) {
            GTEST_SKIP() << std::string(codec) + " SW encoder not in build";
        }
        ucodec_test::YuvFrame yuv;
        yuv.alloc(320, 240);
        ucodec_test::PacketSink sink;
        for (int i = 0; i < kFrames; ++i) {
            ucodec_test::fill_swing(&yuv, i);
            ASSERT_EQ(UCODEC_OK, ucodec_encoder_encode_ram(e, &yuv.frame,
                                                           PacketSink::cb,
                                                           &sink))
                << codec << " frame " << i;
        }
        ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink))
            << codec;
        ucodec_encoder_destroy(e);

        ASSERT_EQ(static_cast<size_t>(kFrames), sink.packets.size())
            << codec;
        const double min_kbits = vbv_min_occupancy_kbits(sink.packets);
        EXPECT_GE(min_kbits, 0.0)
            << codec << " 1 s VBV underflowed on the complexity swing "
            << "(min occupancy " << min_kbits << " kbit)";
    }
}
