// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVDEC cross-validation on real hardware: the direct cuvid engine vs the
 * direct software reference (de265 / vpx-vp9), same input, pixel-exact.
 * Self-skips on machines/builds without NVDEC; the public-API
 * out-of-contract test covers the honest-refusal path. */
#include "corpus_gen.h"
#include "crossval_util.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>
#include <vector>

using namespace ucodec_test;
using namespace ucodec_crossval;

namespace {

bool nvdec_available(const char* codec) {
    ucodec_probe_result r{};
    if (ucodec_probe(&r) != UCODEC_OK) return false;
    for (int i = 0; i < r.n_codec_caps; ++i)
        if (std::strcmp(r.codec_caps[i].codec, codec) == 0)
            return r.codec_caps[i].nvdec == 1;
    return false;
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> out;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
            out.insert(out.end(), buf, buf + n);
        std::fclose(f);
    }
    return out;
}

/* HEVC Main10 corpus: B-frame-free so cuvid's display-order callbacks and
 * pts assignment stay aligned with the software reference (the engine
 * labels a picture with the pts of the packet that produced it). */
const std::vector<uint8_t>& hevc10_corpus() {
    static const std::vector<uint8_t> stream = [] {
        char tmp[] = "/tmp/uc-nv-hevc10-XXXXXX";
        if (!::mkdtemp(tmp)) return std::vector<uint8_t>();
        const std::string path = std::string(tmp) + "/main10.hevc";
        if (!ucodec_corpus::encode_x265(
                path, 320, 240, 10,
                "keyint=10:min-keyint=10:bframes=0:log-level=error", 10))
            return std::vector<uint8_t>();
        return read_file(path);
    }();
    return stream;
}

const std::vector<uint8_t>& vp9p2_corpus() {
    static const std::vector<uint8_t> stream = [] {
        char tmp[] = "/tmp/uc-nv-vp9p2-XXXXXX";
        if (!::mkdtemp(tmp)) return std::vector<uint8_t>();
        const std::string path = std::string(tmp) + "/p2.ivf";
        if (!ucodec_corpus::encode_vp9_ivf(path, 320, 240, 10, "g=10",
                                           true))
            return std::vector<uint8_t>();
        return read_file(path);
    }();
    return stream;
}

} // namespace

TEST(CuvidCrossval, Hevc10DecodePixelExact) {
    if (!nvdec_available("hevc"))
        UC_SKIP_NO_HW("nv", "no NVDEC hevc on this machine/build");
    const std::vector<uint8_t>& stream = hevc10_corpus();
    if (stream.empty()) GTEST_SKIP() << "x265 10-bit encode unavailable";

    const auto direct =
        decode_with("cuvid", "hevc", stream.data(),
                    static_cast<unsigned>(stream.size()));
    const auto ref =
        decode_with("de265", "hevc", stream.data(),
                    static_cast<unsigned>(stream.size()));
    if (direct.empty())
        UC_SKIP_NO_HW("nv", "direct NVDEC has no 10-bit session on this "
                             "machine/driver");
    ASSERT_FALSE(ref.empty()) << "software hevc reference missing";
    ASSERT_FALSE(direct.front().format == UCODEC_FMT_NONE);
    EXPECT_EQ(UCODEC_FMT_P010, direct.front().format)
        << "10-bit NVDEC must deliver the P010 public face";
    compare_frames(direct, ref, "hevc10");
}

TEST(CuvidCrossval, Vp9Profile2DecodePixelExact) {
    if (!nvdec_available("vp9"))
        UC_SKIP_NO_HW("nv", "no NVDEC vp9 on this machine/build");
    const std::vector<uint8_t>& stream = vp9p2_corpus();
    if (stream.empty()) GTEST_SKIP() << "libvpx 10-bit encode unavailable";

    const auto direct =
        decode_with("cuvid", "vp9", stream.data(),
                    static_cast<unsigned>(stream.size()));
    const auto ref =
        decode_with("vpx-vp9", "vp9", stream.data(),
                    static_cast<unsigned>(stream.size()));
    if (direct.empty())
        UC_SKIP_NO_HW("nv", "direct NVDEC has no VP9 Profile2 session on "
                             "this machine/driver");
    ASSERT_FALSE(ref.empty()) << "software vp9 reference missing";
    EXPECT_EQ(UCODEC_FMT_P010, direct.front().format)
        << "10-bit NVDEC must deliver the P010 public face";
    compare_frames(direct, ref, "vp9p2");
}

/* Out-of-contract chroma must surface UCODEC_ERR_UNSUPPORTED through the
 * public API (hardware-only session), never a silent zero-frame success. */
TEST(CuvidCrossval, OutOfContractChromaIsUnsupported) {
    if (!nvdec_available("hevc"))
        UC_SKIP_NO_HW("nv", "no NVDEC hevc on this machine/build");
    char tmp[] = "/tmp/uc-nv-422-XXXXXX";
    if (!::mkdtemp(tmp)) GTEST_SKIP() << "mkdtemp failed";
    const std::string path = std::string(tmp) + "/p422_10.hevc";
    if (!ucodec_corpus::encode_x265(
            path, 320, 240, 4,
            "log-level=error:profile=main422-10", 10, X265_CSP_I422))
        GTEST_SKIP() << "x265 4:2:2 10-bit encode unavailable";
    const std::vector<uint8_t> stream = read_file(path);
    ASSERT_FALSE(stream.empty());

    ucodec_dec_config cfg{};
    cfg.codec = "hevc";
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 0;
    cfg.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* dec = nullptr;
    if (ucodec_decoder_create(&cfg, &dec) != UCODEC_OK)
        UC_SKIP_NO_HW("nv", "no hardware decode session on this machine");
    if (ucodec_decoder_get_path(dec) != UCODEC_PATH_NVDEC) {
        ucodec_decoder_destroy(dec);
        UC_SKIP_NO_HW("nv", "direct NVDEC did not own the session");
    }
    struct Counter {
        int frames = 0;
        static void cb(const ucodec_frame*, void* user) {
            ++static_cast<Counter*>(user)->frames;
        }
    } cnt;
    ucodec_decoder_set_ram_cb(dec, Counter::cb, &cnt);
    ucodec_status st = UCODEC_OK;
    int64_t pts = 0;
    for (const std::vector<uint8_t>& au :
         split_annexb_aus_hevc(stream.data(), stream.size())) {
        st = ucodec_decoder_decode(dec, au.data(),
                                   static_cast<int>(au.size()), pts++);
        if (st != UCODEC_OK) break;
    }
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, st)
        << "4:2:2 must be declined, not silently dropped";
    EXPECT_EQ(0, cnt.frames);
    ucodec_decoder_destroy(dec);
}
