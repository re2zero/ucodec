// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Fallback state machine tests. The probe result is cached per process,
 * so each scenario runs as its own binary with its env set in main()
 * BEFORE the first ucodec call:
 *
 *   fallback_runner ok          - real machine state (whatever it is)
 *   fallback_runner nohw        - UCODEC_FORCE_NO_HW=1
 *   fallback_runner hwfail      - UCODEC_FORCE_HW_FAIL=1
 *   fallback_runner dmabuf-nohw - no-GPU semantics of DMABUF output
 *
 * Spec coverage (TESTING.md):
 *   - hardware available                    -> hw path chosen
 *   - hardware unavailable                  -> SW, or ERR_NO_DEVICE if
 *                                              fallback denied
 *   - hardware present but encode fails     -> SW, or ERR_HW_FAILED
 */
#include "test_util.h"

#include <gtest/gtest.h>

using namespace ucodec_test;

#include <cstdlib>
#include <cstring>
#include <string>

namespace {

/* Matrix row lookup by canonical name (rows always exist). */
const ucodec_codec_caps* caps_for(const ucodec_probe_result& r,
                                  const char* codec) {
    for (int i = 0; i < r.n_codec_caps; ++i)
        if (std::strcmp(r.codec_caps[i].codec, codec) == 0)
            return &r.codec_caps[i];
    return nullptr;
}

ucodec_enc_config enc_cfg(int prefer_hw, int allow_sw) {
    ucodec_enc_config c{};
    c.codec = "h264";
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = 1;
    c.prefer_hw = prefer_hw;
    c.allow_sw_fallback = allow_sw;
    return c;
}

ucodec_dec_config dec_cfg(int prefer_hw, int allow_sw) {
    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = prefer_hw;
    c.allow_sw_fallback = allow_sw;
    c.max_consecutive_errors = 4;
    c.output = UCODEC_OUTPUT_RAM;
    return c;
}

} // namespace

/* ---------------- scenario: real state ---------------- */

TEST(FallbackOk, MatchesProbe) {
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const ucodec_codec_caps* h264 = caps_for(r, "h264");
    const ucodec_codec_caps* hevc = caps_for(r, "hevc");
    ASSERT_NE(nullptr, h264);
    ASSERT_NE(nullptr, hevc);

    ucodec_encoder* e = nullptr;
    { ucodec_enc_config _c = enc_cfg(1, 1); ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&_c, &e)); }
    ucodec_path p = ucodec_encoder_get_path(e);
    if (r.has_vaapi && h264->vaapi_enc) {
        EXPECT_EQ(UCODEC_PATH_VAAPI, p);
    } else if (h264->nvenc) {
        EXPECT_EQ(UCODEC_PATH_NVENC, p);
    } else {
        EXPECT_EQ(UCODEC_PATH_SW, p);
    }
    EXPECT_NE(nullptr, ucodec_encoder_get_path_reason(e));
    ucodec_encoder_destroy(e);

    ucodec_decoder* d = nullptr;
    { ucodec_dec_config _c = dec_cfg(1, 1); ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&_c, &d)); }
    p = ucodec_decoder_get_path(d);
    if (r.has_vaapi && h264->vaapi_dec) {
        EXPECT_EQ(UCODEC_PATH_VAAPI, p);
    } else if (h264->nvdec) {
        EXPECT_EQ(UCODEC_PATH_NVDEC, p);
    } else {
        EXPECT_EQ(UCODEC_PATH_SW, p);
    }
    ucodec_decoder_destroy(d);

    /* fallback denied with real state: only fails if hw is missing */
    ucodec_encoder* e2 = nullptr;
    ucodec_enc_config _c2 = enc_cfg(1, 0);
    ucodec_status st = ucodec_encoder_create(&_c2, &e2);
    if (r.has_vaapi && h264->vaapi_enc) {
        ASSERT_EQ(UCODEC_OK, st);
        EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_encoder_get_path(e2));
        ucodec_encoder_destroy(e2);
    } else if (h264->nvenc) {
        /* hw-to-hw failover is inside prefer_hw; denial only blocks SW */
        ASSERT_EQ(UCODEC_OK, st);
        EXPECT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(e2));
        ucodec_encoder_destroy(e2);
    } else {
        EXPECT_TRUE(st == UCODEC_ERR_NO_DEVICE || st == UCODEC_ERR_HW_FAILED)
            << "st=" << st;
        EXPECT_EQ(nullptr, e2);
    }
}

TEST(FallbackOk, PreferSw) {
    ucodec_encoder* e = nullptr;
    { ucodec_enc_config _c = enc_cfg(0, 0); ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&_c, &e)); }
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    ucodec_encoder_destroy(e);
}

/* ---------------- scenario: forced no hardware ---------------- */

TEST(FallbackNoHw, ProbeReportsNothing) {
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    EXPECT_EQ(0, r.has_vaapi);
    EXPECT_EQ('\0', r.render_node[0]);
    /* Matrix rows exist but every bit is 0 - nothing was verified. */
    for (int i = 0; i < r.n_codec_caps; ++i) {
        EXPECT_EQ(0, r.codec_caps[i].vaapi_enc);
        EXPECT_EQ(0, r.codec_caps[i].vaapi_dec);
        EXPECT_EQ(0, r.codec_caps[i].nvenc);
        EXPECT_EQ(0, r.codec_caps[i].nvdec);
    }
}

TEST(FallbackNoHw, EncoderFallsBackToSw) {
    ucodec_encoder* e = nullptr;
    { ucodec_enc_config _c = enc_cfg(1, 1); ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&_c, &e)); }
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    EXPECT_STRNE("", ucodec_encoder_get_path_reason(e));
    ucodec_encoder_destroy(e);
}

TEST(FallbackNoHw, EncoderWithoutFallbackFails) {
    ucodec_encoder* e = nullptr;
    { ucodec_enc_config _c = enc_cfg(1, 0); EXPECT_EQ(UCODEC_ERR_NO_DEVICE, ucodec_encoder_create(&_c, &e)); }
    EXPECT_EQ(nullptr, e);
}

TEST(FallbackNoHw, DecoderFallsBackToSw) {
    ucodec_decoder* d = nullptr;
    { ucodec_dec_config _c = dec_cfg(1, 1); ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&_c, &d)); }
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
    ucodec_decoder_destroy(d);
}

TEST(FallbackNoHw, DecoderWithoutFallbackFails) {
    ucodec_decoder* d = nullptr;
    { ucodec_dec_config _c = dec_cfg(1, 0); EXPECT_EQ(UCODEC_ERR_NO_DEVICE, ucodec_decoder_create(&_c, &d)); }
    EXPECT_EQ(nullptr, d);
}

/* ---------------- scenario: hw present but trials fail ---------------- */

TEST(FallbackHwFail, ProbeSaysVaapiButNoCaps) {
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    EXPECT_EQ(1, r.has_vaapi); /* node + vaInitialize ok */
    /* but the trials are suppressed -> every matrix bit stays 0 */
    for (int i = 0; i < r.n_codec_caps; ++i) {
        EXPECT_EQ(0, r.codec_caps[i].vaapi_enc);
        EXPECT_EQ(0, r.codec_caps[i].vaapi_dec);
    }
}

TEST(FallbackHwFail, EncoderFallsBackWithReason) {
    ucodec_encoder* e = nullptr;
    { ucodec_enc_config _c = enc_cfg(1, 1); ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&_c, &e)); }
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(e));
    /* reason must be traceable, not silent */
    EXPECT_STRCASENE("hw-ok", ucodec_encoder_get_path_reason(e));
    ucodec_encoder_destroy(e);
}

TEST(FallbackHwFail, EncoderWithoutFallbackHwFailed) {
    ucodec_encoder* e = nullptr;
    { ucodec_enc_config _c = enc_cfg(1, 0); EXPECT_EQ(UCODEC_ERR_HW_FAILED, ucodec_encoder_create(&_c, &e)); }
    EXPECT_EQ(nullptr, e);
}

TEST(FallbackHwFail, DecoderFallsBackWithReason) {
    ucodec_decoder* d = nullptr;
    { ucodec_dec_config _c = dec_cfg(1, 1); ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&_c, &d)); }
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
    EXPECT_STRCASENE("hw-ok", ucodec_decoder_get_path_reason(d));
    ucodec_decoder_destroy(d);
}

TEST(FallbackHwFail, DecoderWithoutFallbackHwFailed) {
    ucodec_decoder* d = nullptr;
    { ucodec_dec_config _c = dec_cfg(1, 0); EXPECT_EQ(UCODEC_ERR_HW_FAILED, ucodec_decoder_create(&_c, &d)); }
    EXPECT_EQ(nullptr, d);
}

/* ---------------- scenario: dmabuf output without hardware ---------------- */

TEST(FallbackDmabufNoHw, CreateIsNoDeviceNeverSw) {
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    ASSERT_EQ(0, r.has_vaapi);
    ASSERT_EQ(0, r.has_nvdec);

    ucodec_decoder* d = nullptr;
    ucodec_dec_config c = dec_cfg(1, 1);
    c.output = UCODEC_OUTPUT_DMABUF;
    /* fallback allowed must NOT matter: no SW hop exists for dmabuf */
    EXPECT_EQ(UCODEC_ERR_NO_DEVICE, ucodec_decoder_create(&c, &d));
    EXPECT_EQ(nullptr, d);
    c.allow_sw_fallback = 0;
    EXPECT_EQ(UCODEC_ERR_NO_DEVICE, ucodec_decoder_create(&c, &d));
    EXPECT_EQ(nullptr, d);
    /* prefer_hw=0 is rejected up front (config, not environment) */
    c.prefer_hw = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
}

/* ---------------- main: scenario selection via argv ---------------- */

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    if (argc < 2) {
        fprintf(stderr, "usage: fallback_runner <ok|nohw|hwfail|dmabuf-nohw>\n");
        return 2;
    }
    std::string scenario = argv[1];
    /* Must be set before the first ucodec call (probe is cached once).
     * Each scenario also runs only its own tests (probe is per-process). */
    if (scenario == "nohw") {
        setenv("UCODEC_FORCE_NO_HW", "1", 1);
        ::testing::GTEST_FLAG(filter) = "FallbackNoHw.*";
    } else if (scenario == "hwfail") {
        /* probe simulates: node present, vaInitialize ok, trials fail. */
        setenv("UCODEC_FORCE_HW_FAIL", "1", 1);
        ::testing::GTEST_FLAG(filter) = "FallbackHwFail.*";
    } else if (scenario == "dmabuf-nohw") {
        setenv("UCODEC_FORCE_NO_HW", "1", 1);
        ::testing::GTEST_FLAG(filter) = "FallbackDmabufNoHw.*";
    } else if (scenario == "ok") {
        ::testing::GTEST_FLAG(filter) = "FallbackOk.*";
    } else {
        fprintf(stderr, "unknown scenario: %s\n", scenario.c_str());
        return 2;
    }
    return RUN_ALL_TESTS();
}
