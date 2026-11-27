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

/* P1-10: the node table is the per-node truth behind the default
 * selection; every enumerated node carries the same codec row set. */
TEST(Probe, NodeTableContract) {
    int total = -1;
    ASSERT_EQ(UCODEC_OK, ucodec_probe_nodes(nullptr, 0, &total));
    ASSERT_GE(total, 0);
    ASSERT_LE(total, UCODEC_MAX_NODES * 64); /* sanity, no fixed cap */

    std::vector<ucodec_node_caps> nodes(
        static_cast<size_t>(total > 0 ? total : 1));
    int again = -1;
    ASSERT_EQ(UCODEC_OK, ucodec_probe_nodes(nodes.data(), total, &again));
    EXPECT_EQ(total, again);

    ucodec_probe_result r{};
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&r));
    for (int i = 0; i < total; ++i) {
        const ucodec_node_caps& n = nodes[static_cast<size_t>(i)];
        EXPECT_GT(std::strlen(n.node), 0u);
        EXPECT_EQ(0, std::strncmp(n.node, "/dev/dri/renderD", 16));
        EXPECT_LT(std::strlen(n.node), sizeof(n.node));
        EXPECT_EQ(r.n_codec_caps, n.n_codec_caps);
        for (int j = 0; j < n.n_codec_caps; ++j) {
            EXPECT_EQ(0, std::strcmp(n.codec_caps[j].codec,
                                      r.codec_caps[j].codec));
            if (!n.vaapi) {
                EXPECT_EQ(0, n.codec_caps[j].vaapi_enc);
                EXPECT_EQ(0, n.codec_caps[j].vaapi_dec);
            }
        }
        if (n.vaapi) {
            EXPECT_GT(std::strlen(n.driver), 0u);
        } else {
            EXPECT_EQ('\0', n.driver[0]);
        }
        if (i > 0) { /* ascending renderD order */
            EXPECT_LT(std::strcmp(nodes[static_cast<size_t>(i - 1)].node,
                                  n.node),
                      0);
        }
    }
}

TEST(Probe, NodeTableCapacityAndArguments) {
    int unused = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_probe_nodes(nullptr, 1, &unused));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_probe_nodes(nullptr, -1, &unused));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_probe_nodes(nullptr, 0, nullptr));

    int total = 0;
    ASSERT_EQ(UCODEC_OK, ucodec_probe_nodes(nullptr, 0, &total));
    if (total == 0) GTEST_SKIP() << "machine exposes no render node";
    ucodec_node_caps one{};
    int count = 0;
    ASSERT_EQ(UCODEC_OK, ucodec_probe_nodes(&one, 1, &count));
    EXPECT_EQ(total, count); /* total is reported, rows are capped */
    EXPECT_GT(std::strlen(one.node), 0u);
    EXPECT_GT(one.n_codec_caps, 0);
}
