// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* P1-10: render-node selection.
 *
 * The pure rule tests run everywhere (constructed node tables); the
 * integration cases pin a real session to an enumerated node and are
 * skipped on machines without the matching hardware.
 */
#include "test_util.h"

#include "common/codec_table.h"
#include "common/probe.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>

namespace {

using BitRow = std::pair<int, int>; /* vaapi_enc, vaapi_dec */

ucodec::NodeCaps make_node(const std::string& path, bool vaapi,
                           const std::map<std::string, BitRow>& bits) {
    ucodec::NodeCaps n;
    n.node = path;
    n.vaapi = vaapi;
    n.driver = vaapi ? "test-driver" : "";
    const int rows = ucodec::codec_table_size();
    n.caps.resize(static_cast<size_t>(rows));
    for (int i = 0; i < rows; ++i) {
        std::snprintf(n.caps[i].codec, sizeof(n.caps[i].codec), "%s",
                      ucodec::codec_table()[i].name);
        const auto it = bits.find(ucodec::codec_table()[i].name);
        if (it != bits.end()) {
            n.caps[i].vaapi_enc = it->second.first;
            n.caps[i].vaapi_dec = it->second.second;
        }
    }
    return n;
}

} // namespace

/* ---- pure selection rule ------------------------------------------ */

TEST(NodeSelect, AutoPrefersCodecCapableNode) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", true, {{"h264", {0, 0}}}));
    nodes.push_back(make_node("/dev/dri/renderD129", true, {{"h264", {1, 1}}}));
    const ucodec::NodeChoice c =
        ucodec::choose_va_node(nodes, "h264", /*encode=*/true, nullptr);
    EXPECT_EQ(ucodec::NodePick::Ok, c.pick);
    EXPECT_EQ(1, c.index);
    EXPECT_TRUE(c.reason.empty());
}

TEST(NodeSelect, AutoFallsBackToFirstVaapiNode) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", true, {{"h264", {0, 0}}}));
    nodes.push_back(make_node("/dev/dri/renderD129", true, {{"h264", {0, 0}}}));
    const ucodec::NodeChoice c =
        ucodec::choose_va_node(nodes, "h264", true, "");
    EXPECT_EQ(ucodec::NodePick::Ok, c.pick);
    EXPECT_EQ(0, c.index);
}

TEST(NodeSelect, AutoWithoutVaapiNodeIsAbsent) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", false, {}));
    const ucodec::NodeChoice c =
        ucodec::choose_va_node(nodes, "h264", true, nullptr);
    EXPECT_EQ(ucodec::NodePick::Absent, c.pick);
    EXPECT_EQ(-1, c.index);
    EXPECT_NE(std::string::npos, c.reason.find("no VAAPI"));
}

TEST(NodeSelect, ExplicitPinsRequestedNode) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", true, {{"h264", {1, 1}}}));
    nodes.push_back(make_node("/dev/dri/renderD129", true, {{"h264", {1, 1}}}));
    /* The second node is equally capable; the pin must still win. */
    const ucodec::NodeChoice c = ucodec::choose_va_node(
        nodes, "h264", true, "/dev/dri/renderD129");
    EXPECT_EQ(ucodec::NodePick::Ok, c.pick);
    EXPECT_EQ(1, c.index);
}

TEST(NodeSelect, ExplicitUnknownNodeIsRejectedByName) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", true, {{"h264", {1, 1}}}));
    const ucodec::NodeChoice c = ucodec::choose_va_node(
        nodes, "h264", true, "/dev/dri/renderD199");
    EXPECT_EQ(ucodec::NodePick::Absent, c.pick);
    EXPECT_EQ(-1, c.index);
    EXPECT_NE(std::string::npos, c.reason.find("renderD199"));
    EXPECT_NE(std::string::npos, c.reason.find("not enumerated"));
}

TEST(NodeSelect, ExplicitVaInitFailedIsRejected) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", false, {}));
    nodes.push_back(make_node("/dev/dri/renderD129", true, {{"h264", {1, 1}}}));
    const ucodec::NodeChoice c = ucodec::choose_va_node(
        nodes, "h264", true, "/dev/dri/renderD128");
    EXPECT_EQ(ucodec::NodePick::Absent, c.pick);
    EXPECT_EQ(0, c.index);
    EXPECT_NE(std::string::npos, c.reason.find("renderD128"));
    EXPECT_NE(std::string::npos, c.reason.find("vaInitialize failed"));
}

TEST(NodeSelect, ExplicitCodecUnsupportedNamesTheNode) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", true, {{"h264", {0, 1}}}));
    const ucodec::NodeChoice c = ucodec::choose_va_node(
        nodes, "h264", /*encode=*/true, "/dev/dri/renderD128");
    EXPECT_EQ(ucodec::NodePick::CodecUnsupported, c.pick);
    EXPECT_EQ(0, c.index);
    EXPECT_NE(std::string::npos, c.reason.find("renderD128"));
    EXPECT_NE(std::string::npos, c.reason.find("no VAAPI h264 encode"));
}

TEST(NodeSelect, DecodeUsesTheDecodeBit) {
    std::vector<ucodec::NodeCaps> nodes;
    nodes.push_back(make_node("/dev/dri/renderD128", true, {{"h264", {1, 0}}}));
    const ucodec::NodeChoice enc =
        ucodec::choose_va_node(nodes, "h264", true, nullptr);
    EXPECT_EQ(ucodec::NodePick::Ok, enc.pick);
    EXPECT_EQ(0, enc.index);
    /* Auto decode falls back to the (only) VAAPI node - the create-time
     * trial gate then records the missing decode support. */
    const ucodec::NodeChoice auto_dec =
        ucodec::choose_va_node(nodes, "h264", false, nullptr);
    EXPECT_EQ(ucodec::NodePick::Ok, auto_dec.pick);
    EXPECT_EQ(0, auto_dec.index);
    /* An explicit pin names the missing capability immediately. */
    const ucodec::NodeChoice dec = ucodec::choose_va_node(
        nodes, "h264", false, "/dev/dri/renderD128");
    EXPECT_EQ(ucodec::NodePick::CodecUnsupported, dec.pick);
    EXPECT_EQ(0, dec.index);
    EXPECT_NE(std::string::npos, dec.reason.find("no VAAPI h264 decode"));
}

/* ---- hardware integration ----------------------------------------- */

namespace {

const ucodec_node_codec_caps* row_for(const ucodec_node_caps& n,
                                      const char* codec) {
    for (int i = 0; i < n.n_codec_caps; ++i)
        if (std::strcmp(n.codec_caps[i].codec, codec) == 0)
            return &n.codec_caps[i];
    return nullptr;
}

int probe_nodes(ucodec_node_caps* out, int cap, int* count) {
    if (ucodec_probe_nodes(out, cap, count) != UCODEC_OK) return -1;
    return 0;
}

} // namespace

TEST(NodeSelect, EncoderExplicitNodePinsTheSession) {
    ucodec_node_caps nodes[UCODEC_MAX_NODES]{};
    int n = 0;
    if (probe_nodes(nodes, UCODEC_MAX_NODES, &n) != 0) FAIL();
    const ucodec_node_caps* pick = nullptr;
    bool any_vaapi = false;
    for (int i = 0; i < n && i < UCODEC_MAX_NODES; ++i) {
        any_vaapi = any_vaapi || nodes[i].vaapi;
        const ucodec_node_codec_caps* r = row_for(nodes[i], "h264");
        if (nodes[i].vaapi && r && r->vaapi_enc) {
            pick = &nodes[i];
            break;
        }
    }
    if (!pick) {
        if (!any_vaapi) UC_SKIP_NO_HW("va", "no VAAPI render node");
        GTEST_SKIP() << "no VAAPI h264 encoder node";
    }

    ucodec_enc_config cfg{};
    cfg.codec = "h264";
    cfg.width = 256; /* NVENC rejects 64x64 on RTX 50 */
    cfg.height = 256;
    cfg.fps = 25;
    cfg.bitrate = 200000;
    cfg.low_latency = 1;
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 0;
    cfg.render_node = pick->node;
    ucodec_encoder* enc = nullptr;
    const ucodec_status st = ucodec_encoder_create(&cfg, &enc);
    ASSERT_EQ(UCODEC_OK, st);
    const std::string reason = ucodec_encoder_get_path_reason(enc);
    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_encoder_get_path(enc));
    EXPECT_NE(std::string::npos, reason.find(pick->node)) << reason;
    ucodec_encoder_destroy(enc);
}

TEST(NodeSelect, DecoderExplicitNodePinsTheSession) {
    ucodec_node_caps nodes[UCODEC_MAX_NODES]{};
    int n = 0;
    if (probe_nodes(nodes, UCODEC_MAX_NODES, &n) != 0) FAIL();
    const ucodec_node_caps* pick = nullptr;
    bool any_vaapi = false;
    for (int i = 0; i < n && i < UCODEC_MAX_NODES; ++i) {
        any_vaapi = any_vaapi || nodes[i].vaapi;
        const ucodec_node_codec_caps* r = row_for(nodes[i], "h264");
        if (nodes[i].vaapi && r && r->vaapi_dec) {
            pick = &nodes[i];
            break;
        }
    }
    if (!pick) {
        if (!any_vaapi) UC_SKIP_NO_HW("va", "no VAAPI render node");
        GTEST_SKIP() << "no VAAPI h264 decoder node";
    }
    const ucodec::CodecDesc* desc = ucodec::find_codec("h264");
    ASSERT_NE(nullptr, desc);
    ASSERT_NE(nullptr, desc->trial_stream);

    ucodec_dec_config cfg{};
    cfg.codec = "h264";
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 0;
    cfg.render_node = pick->node;
    ucodec_decoder* dec = nullptr;
    const ucodec_status st = ucodec_decoder_create(&cfg, &dec);
    ASSERT_EQ(UCODEC_OK, st);
    const std::string reason = ucodec_decoder_get_path_reason(dec);
    EXPECT_EQ(UCODEC_PATH_VAAPI, ucodec_decoder_get_path(dec));
    EXPECT_NE(std::string::npos, reason.find(pick->node)) << reason;
    EXPECT_EQ(UCODEC_OK,
              ucodec_decoder_decode(dec, desc->trial_stream,
                                    static_cast<int>(desc->trial_stream_len), 0));
    ucodec_decoder_destroy(dec);
}

TEST(NodeSelect, AbsentNodeNeverRunsOnAnotherGpu) {
    ucodec_probe_result p{};
    ASSERT_EQ(UCODEC_OK, ucodec_probe(&p));

    ucodec_enc_config cfg{};
    cfg.codec = "h264";
    cfg.width = 256; /* NVENC rejects 64x64 on RTX 50 */
    cfg.height = 256;
    cfg.fps = 25;
    cfg.bitrate = 200000;
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 0;
    cfg.render_node = "/dev/dri/renderD199";
    ucodec_encoder* enc = nullptr;
    const ucodec_status st = ucodec_encoder_create(&cfg, &enc);
    if (p.has_vaapi) {
        ASSERT_EQ(UCODEC_ERR_HW_FAILED, st);
        ASSERT_EQ(nullptr, enc);
        /* The refusal reason is not readable without a handle; the
         * session's own reason trail lives in the create log. */
    } else if (p.has_nvenc) {
        /* render_node is a VAAPI field: NVENC addresses the CUDA device
         * and ignores it, so the session is expected to work. */
        ASSERT_EQ(UCODEC_OK, st);
        EXPECT_EQ(UCODEC_PATH_NVENC, ucodec_encoder_get_path(enc));
        ucodec_encoder_destroy(enc);
    } else {
        EXPECT_EQ(UCODEC_ERR_NO_DEVICE, st);
    }
}

TEST(NodeSelect, NodeWithoutCodecFallsBackWithTheNodeInTheReason) {
    ucodec_node_caps nodes[UCODEC_MAX_NODES]{};
    int n = 0;
    if (probe_nodes(nodes, UCODEC_MAX_NODES, &n) != 0) FAIL();
    const ucodec_node_caps* pick = nullptr;
    for (int i = 0; i < n && i < UCODEC_MAX_NODES; ++i) {
        const ucodec_node_codec_caps* r = row_for(nodes[i], "h264");
        if (nodes[i].vaapi && r && !r->vaapi_enc) {
            pick = &nodes[i];
            break;
        }
    }
    if (!pick) GTEST_SKIP() << "every VAAPI node can encode h264";

    ucodec_enc_config cfg{};
    cfg.codec = "h264";
    cfg.width = 256; /* NVENC rejects 64x64 on RTX 50 */
    cfg.height = 256;
    cfg.fps = 25;
    cfg.bitrate = 200000;
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 1;
    cfg.render_node = pick->node;
    ucodec_encoder* enc = nullptr;
    const ucodec_status st = ucodec_encoder_create(&cfg, &enc);
    if (st != UCODEC_OK) GTEST_SKIP() << "no software encoder to fall back to";
    const std::string reason = ucodec_encoder_get_path_reason(enc);
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_encoder_get_path(enc));
    EXPECT_NE(std::string::npos, reason.find(pick->node)) << reason;
    EXPECT_NE(std::string::npos, reason.find("no VAAPI h264 encode"))
        << reason;
    ucodec_encoder_destroy(enc);
}
