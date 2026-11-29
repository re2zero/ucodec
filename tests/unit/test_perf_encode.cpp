// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* S1 gate: 1080p static encode >= 60 FPS on the x264 single-thread
 * baseline (UCODEC_ENC_THREADS=1 is set by the ctest environment). */
#include "test_util.h"

#include <gtest/gtest.h>

using namespace ucodec_test;

#include <chrono>
#include <cstdio>
#include <cstdlib>

TEST(PerfEncode, Fps1080pBaseline) {
    ucodec_enc_config c{};
    c.codec = "h264";
    c.width = 1920;
    c.height = 1080;
    c.fps = 60;
    c.bitrate = 8000000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &e));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(1920, 1080);
    yuv.fill(0); /* static content = the "静态编码" baseline */
    ucodec_test::PacketSink sink;

    const int kFrames = 200;
    /* warmup (encoder init, first-frame allocs) */
    for (int i = 0; i < 5; ++i)
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb, &sink));
    sink.clear();

    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kFrames; ++i) {
        yuv.frame.pts = i;
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb, &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(e, PacketSink::cb, &sink));
    auto t1 = std::chrono::steady_clock::now();

    double secs = std::chrono::duration<double>(t1 - t0).count();
    double fps = kFrames / secs;
    int threads = 1;
    if (const char* t = ::getenv("UCODEC_ENC_THREADS"))
        threads = std::atoi(t) > 0 ? std::atoi(t) : 1;

    const char* min_env = ::getenv("UCODEC_PERF_MIN_FPS");
    const double min_fps = min_env ? std::atof(min_env) : 60.0;

    std::printf("[perf] 1080p h264 sw encode: %.1f FPS (threads=%d, "
                "%.1f MB payload, min gate %.0f FPS)\n",
                fps, threads, sink.total_bytes / 1e6, min_fps);
    EXPECT_GE(fps, min_fps);

    ucodec_encoder_destroy(e);
}

/* AV1 recording release gate (TESTING.md 4.8): the default must sustain
 * 1080p30 and keep the screen-recorder RSS bound. Opt-in because a 1080p
 * SVT-AV1 session costs several seconds and ~1.5 GB peak in the test
 * process; the release checklist runs it explicitly:
 *
 *   UCODEC_AV1_RECORD_GATE=1 \
 *     build-all/tests/unit/uc-test-perf \
 *     --gtest_filter=PerfEncode.Av1Recording1080pRealtime
 *
 * Content is the encode harness's moving 8x8 checkerboard, the same
 * corpus behind the preset table in TESTING.md. The default preset was
 * measured at 53-62 fps (preset 6: 14-17 fps) and 1.37-1.49 GB peak;
 * 25 fps is the regression floor (30 fps is the product target, and the
 * margin absorbs desktop load), while 1.6 GiB is the recorder RSS bound.
 * 4K AV1 recording stays below realtime on software (preset 9 ~11.5 fps
 * / ~3.9 GB) and is not gated here. */
TEST(PerfEncode, Av1Recording1080pRealtime) {
    if (const char* gate = ::getenv("UCODEC_AV1_RECORD_GATE");
        !gate || std::atoi(gate) <= 0) {
        GTEST_SKIP() << "opt-in release gate: set UCODEC_AV1_RECORD_GATE=1";
    }
    constexpr int kWidth = 1920, kHeight = 1080;
    constexpr int kWarmup = 10, kFrames = 300;
    constexpr double kMinFps = 25.0;
    constexpr long kMaxPeakKb = 1600L * 1024;

    /* The gate measures the product default, not a process override: the
     * h264 perf test's ctest environment sets UCODEC_ENC_THREADS=1. */
    ::unsetenv("UCODEC_ENC_THREADS");

    ucodec_enc_config c{};
    c.codec = "av1";
    c.width = kWidth;
    c.height = kHeight;
    c.fps = 30;
    c.bitrate = 8000000;
    c.low_latency = 0; /* recording profile: RA + B frames */
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK || !e)
        GTEST_SKIP() << "svt-av1 SW encoder not in build";
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));

    ucodec_test::YuvFrame yuv;
    yuv.alloc(kWidth, kHeight);
    struct CountSink {
        int64_t packets = 0, bytes = 0;
        static void cb(const uint8_t* data, int size, int64_t, int64_t, int,
                       void* user) {
            (void)data;
            auto* s = static_cast<CountSink*>(user);
            ++s->packets;
            s->bytes += size;
        }
    } sink;

    /* Moving 8x8 checkerboard, frame-shifted by one: whole-frame motion
     * is the hard case for the RA structure (same generator as the
     * encode harness and the TESTING.md 4.8 measurements). */
    auto fill = [&](int index) {
        yuv.frame.pts = index;
        for (int r = 0; r < kHeight; ++r) {
            uint8_t* row = yuv.y.data() + static_cast<size_t>(r) * kWidth;
            for (int col = 0; col < kWidth; ++col)
                row[col] =
                    static_cast<uint8_t>((col / 8 + r / 8 + index) & 0xff);
        }
        for (size_t i = 0; i < yuv.u.size(); ++i)
            yuv.u[i] = static_cast<uint8_t>((i * 5 + index * 3) & 0xff);
        for (size_t i = 0; i < yuv.v.size(); ++i)
            yuv.v[i] = static_cast<uint8_t>((i * 7 + index) & 0xff);
    };

    for (int i = 0; i < kWarmup; ++i) {
        fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, CountSink::cb,
                                            &sink));
    }
    sink = CountSink{};
    auto peak_kb = []() -> long {
        FILE* f = std::fopen("/proc/self/status", "r");
        if (!f) return -1;
        char line[256];
        long kb = -1;
        while (std::fgets(line, sizeof(line), f)) {
            if (std::strncmp(line, "VmHWM:", 6) == 0) {
                kb = std::atol(line + 6);
                break;
            }
        }
        std::fclose(f);
        return kb;
    };
    const long peak_before = peak_kb();

    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kFrames; ++i) {
        fill(kWarmup + i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(e, &yuv.frame, CountSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_flush(e, CountSink::cb, &sink));
    auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    const double fps = kFrames / secs;
    const long peak_after = peak_kb();
    std::printf("[perf] 1080p av1 recording (preset default): %.1f FPS, "
                "peak RSS %ld MB (was %ld), %.1f MB payload\n",
                fps, peak_after / 1024, peak_before / 1024,
                sink.bytes / 1e6);
    ucodec_encoder_destroy(e);

    EXPECT_GE(fps, kMinFps)
        << "the AV1 recording default must sustain 1080p30";
    if (peak_before > 0 && peak_before <= kMaxPeakKb) {
        EXPECT_LE(peak_after, kMaxPeakKb)
            << "AV1 recording peak RSS exceeded the 1.6 GiB recorder bound";
    } else {
        GTEST_LOG_(INFO) << "peak RSS was already above the bound before "
                            "this test; run it under --gtest_filter";
    }
}
