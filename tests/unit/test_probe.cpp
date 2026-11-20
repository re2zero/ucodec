// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Probe tests: contract holds on any machine (with/without GPU). */
#include "test_util.h"

#include <gtest/gtest.h>

namespace {

/* Matrix row lookup by canonical name; nullptr means the row is absent,
 * which every caller here treats as a contract failure. */
const ucodec_codec_caps* caps_for(const ucodec_probe_result& r,
                                  const char* codec) {
    for (int i = 0; i < r.n_codec_caps; ++i)
        if (std::strcmp(r.codec_caps[i].codec, codec) == 0)
            return &r.codec_caps[i];
    return nullptr;
}

} // namespace

TEST(Probe, NullArg) {
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_probe(nullptr));
}

TEST(Probe, ConsistentResult) {
    ucodec_probe_result r{};
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    /* The matrix always enumerates the codec table, GPU or not. */
    ASSERT_GT(r.n_codec_caps, 0);
    ASSERT_LE(r.n_codec_caps, UCODEC_MAX_CODECS);
    for (int i = 0; i < r.n_codec_caps; ++i) {
        const ucodec_codec_caps& c = r.codec_caps[i];
        /* probe result is a POD - strings must be NUL terminated */
        EXPECT_GT(std::strlen(c.codec), 0u);
        EXPECT_LT(std::strlen(c.codec), sizeof(c.codec));
    }
    /* Both shipped codecs must have a row. */
    ASSERT_NE(nullptr, caps_for(r, "h264"));
    ASSERT_NE(nullptr, caps_for(r, "hevc"));

    if (r.has_vaapi) {
        EXPECT_GT(std::strlen(r.render_node), 0u);
        EXPECT_EQ(0, std::strncmp(r.render_node, "/dev/dri/", 9));
        EXPECT_LT(std::strlen(r.render_node), sizeof(r.render_node));
    } else {
        /* Without VAAPI no vaapi trial ran: matrix bits stay 0. */
        for (int i = 0; i < r.n_codec_caps; ++i) {
            EXPECT_EQ(0, r.codec_caps[i].vaapi_enc);
            EXPECT_EQ(0, r.codec_caps[i].vaapi_dec);
        }
    }

    /* Path-level bits are the OR of their per-codec matrix bits. */
    int nvenc_any = 0, nvdec_any = 0;
    for (int i = 0; i < r.n_codec_caps; ++i) {
        nvenc_any |= r.codec_caps[i].nvenc;
        nvdec_any |= r.codec_caps[i].nvdec;
    }
    EXPECT_EQ(r.has_nvenc, nvenc_any);
    EXPECT_EQ(r.has_nvdec, nvdec_any);
}

TEST(Probe, LastReasonAvailable) {
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const char* why = ucodec_probe_last_reason();
    ASSERT_NE(nullptr, why);
    EXPECT_GT(std::strlen(why), 0u);
}

TEST(Probe, RepeatCallsStable) {
    ucodec_probe_result a{}, b{};
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&a));
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&b));
    EXPECT_EQ(a.has_vaapi, b.has_vaapi);
    EXPECT_EQ(0, std::strcmp(a.render_node, b.render_node));
    ASSERT_EQ(a.n_codec_caps, b.n_codec_caps);
    for (int i = 0; i < a.n_codec_caps; ++i) {
        EXPECT_EQ(0, std::strcmp(a.codec_caps[i].codec, b.codec_caps[i].codec));
        EXPECT_EQ(a.codec_caps[i].vaapi_enc, b.codec_caps[i].vaapi_enc);
        EXPECT_EQ(a.codec_caps[i].vaapi_dec, b.codec_caps[i].vaapi_dec);
        EXPECT_EQ(a.codec_caps[i].nvenc, b.codec_caps[i].nvenc);
        EXPECT_EQ(a.codec_caps[i].nvdec, b.codec_caps[i].nvdec);
    }
}
