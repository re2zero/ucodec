// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Probe tests: contract holds on any machine (with/without GPU). */
#include "test_util.h"

#include <gtest/gtest.h>

TEST(Probe, NullArg) {
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_probe(nullptr));
}

TEST(Probe, ConsistentResult) {
    ucodec_probe_result r{};
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    /* Whatever the machine, the result must be internally consistent. */
    if (r.has_vaapi) {
        EXPECT_GT(strlen(r.render_node), 0u);
        EXPECT_EQ(0, strncmp(r.render_node, "/dev/dri/", 9));
        /* probe result is a POD - strings must be NUL terminated */
        EXPECT_LT(strlen(r.render_node), sizeof(r.render_node));
    } else {
        EXPECT_EQ(0, r.has_vaapi_h264_enc);
        EXPECT_EQ(0, r.has_vaapi_h264_dec);
        EXPECT_EQ(0, r.has_vaapi_hevc_enc);
        EXPECT_EQ(0, r.has_vaapi_hevc_dec);
    }
}

TEST(Probe, LastReasonAvailable) {
    ucodec_probe_result r;
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    const char* why = ucodec_probe_last_reason();
    ASSERT_NE(nullptr, why);
    EXPECT_GT(strlen(why), 0u);
}

TEST(Probe, RepeatCallsStable) {
    ucodec_probe_result a{}, b{};
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&a));
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&b));
    EXPECT_EQ(a.has_vaapi, b.has_vaapi);
    EXPECT_EQ(0, strcmp(a.render_node, b.render_node));
    EXPECT_EQ(a.has_vaapi_h264_enc, b.has_vaapi_h264_enc);
}
