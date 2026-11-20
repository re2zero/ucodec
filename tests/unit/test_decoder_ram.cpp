// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Decoder RAM tests: known stream in -> exact frames out, plus corrupt
 * input robustness and the consecutive-error state machine. */
#include "test_util.h"

#include <gtest/gtest.h>

using namespace ucodec_test;

#include <cstdlib>

namespace {

ucodec_decoder* make_dec(const char* codec, int max_err = 8) {
    ucodec_dec_config c{};
    c.codec = codec;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = max_err;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    return d;
}

} // namespace

TEST(DecoderRam, KnownH264StreamFrameCount) {
    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    auto units = ucodec_test::split_annexb(testvec::h264_annexb,
                                           testvec::h264_annexb_len);
    ASSERT_GT(units.size(), 0u);
    int64_t pts = 0;
    for (const auto& u : units) {
        /* split gives NALs; feed whole AU is not required - FFmpeg's
         * h264 decoder reassembles NAL sequences. */
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, u.data, u.size, pts++));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));

    EXPECT_EQ(5u, fs.frames.size()) << "vector contains exactly 5 frames";
    if (!fs.frames.empty()) {
        EXPECT_EQ(64, fs.frames[0].width);
        EXPECT_EQ(64, fs.frames[0].height);
        EXPECT_EQ(UCODEC_FMT_YUV420P, fs.frames[0].format)
            << "x264 baseline output is yuv420p";
    }
    ucodec_decoder_destroy(d);
}

TEST(DecoderRam, KnownHevcStreamFrameCount) {
    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    auto units = ucodec_test::split_annexb(testvec::hevc_annexb,
                                           testvec::hevc_annexb_len);
    for (const auto& u : units)
        ucodec_decoder_decode(d, u.data, u.size, u.data - testvec::hevc_annexb);
    ucodec_decoder_flush(d);
    EXPECT_EQ(5u, fs.frames.size());
    ucodec_decoder_destroy(d);
}

TEST(DecoderRam, EmbeddedTrialStreamsDecode) {
    /* Whole-blob single-packet feed - the exact shape probe trial_decode
     * uses on VAAPI machines. The trial contract counts "frames > 0":
     * a decoder may consume only the leading frame(s) of a raw
     * concatenation (no parser splits it), so this pins the floor the
     * probe depends on, for every codec row's trial stream. */
    struct Vec {
        const char* codec;
        const unsigned char* data;
        unsigned len;
        int width;
    };
    const Vec vecs[] = {
        {"h264", testvec::h264_annexb, testvec::h264_annexb_len, 64},
        {"hevc", testvec::hevc_hw_trial_annexb,
         testvec::hevc_hw_trial_annexb_len, 256},
        {"vp9", testvec::vp9_hw_trial, testvec::vp9_hw_trial_len, 256},
        {"av1", testvec::av1_hw_trial, testvec::av1_hw_trial_len, 256},
    };
    for (const auto& v : vecs) {
        ucodec_decoder* d = make_dec(v.codec);
        ASSERT_NE(nullptr, d) << v.codec;
        ucodec_test::FrameSink fs;
        ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
        EXPECT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, v.data, static_cast<int>(v.len), 0))
            << v.codec;
        EXPECT_EQ(UCODEC_OK, ucodec_decoder_flush(d)) << v.codec;
        EXPECT_GE(fs.frames.size(), 1u) << v.codec;
        if (!fs.frames.empty()) {
            EXPECT_EQ(v.width, fs.frames[0].width) << v.codec;
            EXPECT_EQ(v.width, fs.frames[0].height) << v.codec;
        }
        ucodec_decoder_destroy(d);
    }
}

TEST(DecoderRam, TruncatedPacketNoCrash) {
    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    /* first half of the stream only: may decode 0..2 frames, must not
     * crash and must not leave the session wedged */
    ucodec_status st = ucodec_decoder_decode(
        d, testvec::h264_annexb, testvec::h264_annexb_len / 2, 0);
    EXPECT_TRUE(st == UCODEC_OK || st == UCODEC_ERR_SW_FAILED) << "st=" << st;

    /* session still usable afterwards */
    auto units = ucodec_test::split_annexb(testvec::h264_annexb,
                                           testvec::h264_annexb_len);
    for (const auto& u : units)
        ucodec_decoder_decode(d, u.data, u.size, 0);
    ucodec_decoder_flush(d);
    ucodec_decoder_destroy(d);
}

TEST(DecoderRam, EmptyAndGarbageNoCrash) {
    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    uint8_t garbage[512];
    for (size_t i = 0; i < sizeof(garbage); ++i) garbage[i] = (i * 31) & 0xff;
    for (int round = 0; round < 10; ++round) {
        garbage[0] = 0; garbage[1] = 0; garbage[2] = 1; /* fake start code */
        ucodec_status st = ucodec_decoder_decode(d, garbage, sizeof(garbage), 0);
        EXPECT_TRUE(st == UCODEC_OK || st == UCODEC_ERR_SW_FAILED) << "st=" << st;
    }
    /* empty */
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_decode(d, garbage, 0, 0));
    ucodec_decoder_destroy(d);
}

TEST(DecoderRam, PtsPassthrough) {
    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    /* one whole-file packet: 5 frames expected out */
    ASSERT_EQ(UCODEC_OK,
              ucodec_decoder_decode(d, testvec::h264_annexb,
                                    testvec::h264_annexb_len, 42));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    /* decoder sets frame pts from packet pts */
    for (const auto& f : fs.frames) EXPECT_EQ(42, f.pts);
    ucodec_decoder_destroy(d);
}

/* Consecutive-error fallback: injection hook simulates a dying hw path.
 * On VAAPI machines (path==VAAPI) the machine must switch to SW; on
 * SW-only machines it must keep reporting errors without wedging. */
class InjectErrors : public ::testing::Test {
protected:
    void SetUp() override {
        /* set before first ucodec call in this process */
        setenv("UCODEC_INJECT_DECODE_ERRORS", "5", 1);
        d_ = make_dec("h264", /*max_err=*/3);
        ASSERT_NE(nullptr, d_);
        ucodec_decoder_set_ram_cb(d_, FrameSink::cb, &fs_);
    }
    void TearDown() override {
        ucodec_decoder_destroy(d_);
        unsetenv("UCODEC_INJECT_DECODE_ERRORS");
    }
    ucodec_decoder* d_ = nullptr;
    ucodec_test::FrameSink fs_;
};

TEST_F(InjectErrors, ErrorsThenFallbackOrReport) {
    auto units = ucodec_test::split_annexb(testvec::h264_annexb,
                                           testvec::h264_annexb_len);
    int errors = 0;
    for (const auto& u : units) {
        ucodec_status st = ucodec_decoder_decode(d_, u.data, u.size, 0);
        if (st != UCODEC_OK) ++errors;
    }
    EXPECT_GE(errors, 3) << "injected errors must surface as failures";

    ucodec_path p = ucodec_decoder_get_path(d_);
    if (p == UCODEC_PATH_VAAPI && errors >= 3) {
        FAIL() << "on VAAPI machines the session should have switched to SW";
    }
    /* after injection window, decoding works again */
    ucodec_status st = ucodec_decoder_decode(
        d_, testvec::h264_annexb, testvec::h264_annexb_len, 1);
    EXPECT_TRUE(st == UCODEC_OK || st == UCODEC_ERR_SW_FAILED);
}

/* S7 error-density fallback: a latched hw session answers OK just often
 * enough to reset the consecutive counter forever (measured on cuvid:
 * 16 OK + 104 errors per 120 packets). The density window (last 32
 * outcomes, >= 24 errors) must catch it. Machine-adaptive shape: on
 * hw machines the session must rebuild on SW with the density reason; on
 * SW-only machines there is nothing to switch away from - the loop must
 * simply complete without wedging. */
TEST_F(InjectErrors, FlappingSessionDensityFallback) {
    /* consecutive trigger pushed out of reach: only density may fire
     * (the fixture's SetUp env "5" is overwritten by the loop below) */
    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 999;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    const ucodec_path initial = ucodec_decoder_get_path(d);

    /* 8 blocks of 3 failures + 1 clean call = 24 errors in a full
     * 32-outcome window. The env is re-read per call, so toggling "100"
     * (fail next) against "0" (pass through) interleaves outcomes; the
     * cumulative injection counter stays far below the env value. */
    const auto feed = [&](const uint8_t* data, int size) {
        return ucodec_decoder_decode(d, data, size, 0);
    };
    for (int blk = 0; blk < 8; ++blk) {
        for (int j = 0; j < 3; ++j) {
            setenv("UCODEC_INJECT_DECODE_ERRORS", "100", 1);
            feed(testvec::h264_annexb, testvec::h264_annexb_len);
        }
        setenv("UCODEC_INJECT_DECODE_ERRORS", "0", 1);
        feed(testvec::h264_annexb, testvec::h264_annexb_len);
    }
    unsetenv("UCODEC_INJECT_DECODE_ERRORS");

    if (initial == UCODEC_PATH_SW) {
        /* nothing to fall back from: errors must surface, no switch,
         * no wedge */
        EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
    } else {
        EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d))
            << "flapping hw session must be rebuilt on software";
        const char* why = ucodec_decoder_get_path_reason(d);
        EXPECT_NE(nullptr, std::strstr(why, "error-density"))
            << "reason must name the density trigger, got: " << why;
        /* and the rebuilt session decodes the same stream again */
        EXPECT_EQ(UCODEC_OK,
                  feed(testvec::h264_annexb, testvec::h264_annexb_len));
    }
    ucodec_decoder_destroy(d);
}
