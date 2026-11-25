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

/* HEVC Main10 corpus: B-frame-free (low-latency) shape; the reordered
 * display-order coverage (P0-3a PTS map) lives in the bframes=3 tests
 * below. */
const std::vector<uint8_t>& hevc10_corpus() {
    static const std::vector<uint8_t> stream = [] {
        char tmp[] = "/tmp/uc-nv-hevc10-XXXXXX";
        if (!::mkdtemp(tmp)) return std::vector<uint8_t>();
        ucodec_corpus::register_temp_dir(tmp);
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
        ucodec_corpus::register_temp_dir(tmp);
        const std::string path = std::string(tmp) + "/p2.ivf";
        if (!ucodec_corpus::encode_vp9_ivf(path, 320, 240, 10, "g=10",
                                           true))
            return std::vector<uint8_t>();
        return read_file(path);
    }();
    return stream;
}

struct PtsDecode {
    std::vector<ucodec_test::FrameSink::Frame> frames;
    ucodec_path path = UCODEC_PATH_SW;
    ucodec_status st = UCODEC_OK;
};

/* Feed AUs in decode order with their container (display) PTS through
 * the public API: prefer_hw + allow_sw_fallback=0 keeps the session on
 * hardware or fails; prefer_hw=0 selects the codec row's software
 * engine (de265 / openh264). */
PtsDecode decode_with_pts(const char* codec, bool prefer_hw,
                          const std::vector<uint8_t>& stream,
                          const std::vector<int64_t>& au_pts) {
    PtsDecode out;
    ucodec_dec_config cfg{};
    cfg.codec = codec;
    cfg.prefer_hw = prefer_hw ? 1 : 0;
    cfg.allow_sw_fallback = prefer_hw ? 0 : 1;
    cfg.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* dec = nullptr;
    out.st = ucodec_decoder_create(&cfg, &dec);
    if (out.st != UCODEC_OK) return out;
    out.path = ucodec_decoder_get_path(dec);
    ucodec_test::FrameSink sink;
    ucodec_decoder_set_ram_cb(dec, FrameSink::cb, &sink);
    const bool hevc = std::strcmp(codec, "hevc") == 0;
    const auto aus = hevc ? split_annexb_aus_hevc(stream.data(),
                                                  stream.size())
                          : split_annexb_aus(stream.data(), stream.size());
    if (aus.size() != au_pts.size()) {
        out.st = UCODEC_ERR_INTERNAL;
        ucodec_decoder_destroy(dec);
        return out;
    }
    for (size_t i = 0; i < aus.size(); ++i) {
        out.st = ucodec_decoder_decode(
            dec, aus[i].data(), static_cast<int>(aus[i].size()), au_pts[i]);
        if (out.st != UCODEC_OK) break;
    }
    if (out.st == UCODEC_OK) out.st = ucodec_decoder_flush(dec);
    out.frames = std::move(sink.frames);
    ucodec_decoder_destroy(dec);
    return out;
}

/* P0-3a acceptance: a reordered stream (bframes=3) fed in decode order
 * with display PTS must come back in display order carrying each
 * picture's own PTS (0..N-1), pixel-identical to the software
 * reference. This pins the cuvid display-timestamp contract: a
 * decode-time CurrPicIdx map labels every picture with its successor's
 * PTS (the parser decodes one AU late) and fails here.
 * Returns false when no hw session existed (caller skips honestly -
 * GTEST_SKIP inside a helper would only leave the helper). */
bool check_bframes_display_pts(const char* codec,
                               const std::vector<uint8_t>& stream,
                               const std::vector<int64_t>& au_pts) {
    const PtsDecode hw = decode_with_pts(codec, true, stream, au_pts);
    if (hw.st == UCODEC_ERR_NO_DEVICE || hw.st == UCODEC_ERR_HW_FAILED)
        return false;
    EXPECT_EQ(UCODEC_OK, hw.st);
    EXPECT_EQ(UCODEC_PATH_NVDEC, hw.path)
        << "hardware-only session must stay on NVDEC";
    EXPECT_EQ(au_pts.size(), hw.frames.size())
        << "display-order output must deliver every picture";
    for (size_t i = 0; i < hw.frames.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), hw.frames[i].pts)
            << "frame " << i << " must carry its display PTS";

    const PtsDecode ref = decode_with_pts(codec, false, stream, au_pts);
    EXPECT_EQ(UCODEC_OK, ref.st) << "software reference failed";
    EXPECT_EQ(au_pts.size(), ref.frames.size());
    if (ref.st == UCODEC_OK) compare_frames(hw.frames, ref.frames, codec);
    return true;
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
    ucodec_corpus::register_temp_dir(tmp);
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

/* ---- P0-3a: B-frame display-order PTS through cuvid ----------------- */

TEST(CuvidCrossval, HevcBframesDisplayOrderPts) {
    if (!nvdec_available("hevc"))
        UC_SKIP_NO_HW("nv", "no NVDEC hevc on this machine/build");
    char tmp[] = "/tmp/uc-nv-hevc-bf3-XXXXXX";
    if (!::mkdtemp(tmp)) GTEST_SKIP() << "mkdtemp failed";
    ucodec_corpus::register_temp_dir(tmp);
    const std::string path = std::string(tmp) + "/bf3.hevc";
    std::vector<int64_t> au_pts;
    if (!ucodec_corpus::encode_x265(
            path, 320, 240, 30,
            "bframes=3:b-pyramid=1:keyint=30:log-level=error", 8,
            X265_CSP_I420, &au_pts))
        GTEST_SKIP() << "x265 8-bit encoder unavailable";
    const std::vector<uint8_t> stream = read_file(path);
    ASSERT_FALSE(stream.empty());
    if (!check_bframes_display_pts("hevc", stream, au_pts))
        UC_SKIP_NO_HW("nv", "direct NVDEC has no B-frame session");
}

TEST(CuvidCrossval, H264BframesDisplayOrderPts) {
    if (!nvdec_available("h264"))
        UC_SKIP_NO_HW("nv", "no NVDEC h264 on this machine/build");
    char tmp[] = "/tmp/uc-nv-h264-bf3-XXXXXX";
    if (!::mkdtemp(tmp)) GTEST_SKIP() << "mkdtemp failed";
    ucodec_corpus::register_temp_dir(tmp);
    const std::string path = std::string(tmp) + "/bf3.h264";
    std::vector<int64_t> au_pts;
    if (!ucodec_corpus::encode_x264(path, 320, 240, 30,
                                    "bframes=3:keyint=30", &au_pts))
        GTEST_SKIP() << "x264 encoder unavailable";
    const std::vector<uint8_t> stream = read_file(path);
    ASSERT_FALSE(stream.empty());
    if (!check_bframes_display_pts("h264", stream, au_pts))
        UC_SKIP_NO_HW("nv", "direct NVDEC has no B-frame session");
}
