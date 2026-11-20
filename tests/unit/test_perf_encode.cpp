// SPDX-License-Identifier: MIT OR Apache-2.0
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
