// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* E1 cross-validation (DESIGN-ENGINES.md decision 1.2): the direct
 * NV hardware engines vs the FFEngine comparison adapters, same input
 * frames on the same driver. Gate = bit-exact bitstreams (encode) and
 * pixel-exact NV12 + pts sequences (decode). Self-skips on
 * machines/builds without NVENC hardware or when the comparison
 * engine is not built. Helpers live in crossval_util.h. */
#include "crossval_util.h"

using namespace ucodec_test;
using namespace ucodec_crossval;

namespace {

ucodec::EncConfig nv_enc_cfg(bool low_latency) {
    ucodec::EncConfig c;
    c.codec = "h264";
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = low_latency;
    return c;
}

} // namespace

TEST(NvencCrossval, LowLatencyBitExact) {
    compare_packets(encode_with("nvenc", nv_enc_cfg(true), 40),
                    encode_with("ff-nvenc", nv_enc_cfg(true), 40),
                    "low_latency");
}

TEST(NvencCrossval, RecordingBitExact) {
    /* Recording shape: bf=3 on the h264 row (S7), the driver's default
     * preset for the wrapper. Bit-exact here also pins the reorder/dts
     * arithmetic of both engines. */
    compare_packets(encode_with("nvenc", nv_enc_cfg(false), 40),
                    encode_with("ff-nvenc", nv_enc_cfg(false), 40),
                    "recording");
}

TEST(CuvidCrossval, DecodePixelExact) {
    compare_frames(decode_with("cuvid", "h264", testvec::h264_annexb,
                               testvec::h264_annexb_len),
                   decode_with("ff-cuvid", "h264", testvec::h264_annexb,
                               testvec::h264_annexb_len));
}

/* E5d completion (session 19): the direct NVDEC engine must decode
 * Main10 content into P010 (the driver's P016 surface carries the same
 * 10-bit-in-high-bits layout) and match the software decoder's planar
 * yuv420p10le pixel-exact. The corpus is B-frame-free so decode order
 * equals display order: cuvid labels display callbacks with the pts of
 * the packet that produced the picture, and a synthetic caller that
 * assigns pts by decode index would otherwise compare display-order
 * timestamps against decode-order ones (ff-cuvid shows the same shape).
 * The fleet's P600 (GP107 NVDEC) is the reference node; machines
 * without 10-bit NVDEC self-skip through the empty direct stream while
 * the software leg stays available. */
TEST(CuvidCrossval, Hevc10DecodePixelExact) {
    std::string ffmpeg = "ffmpeg";
    if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
    if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0)
        GTEST_SKIP() << "ffmpeg CLI unavailable";
    char tmp[] = "/tmp/uc-e5d-nv-XXXXXX";
    if (!::mkdtemp(tmp)) GTEST_SKIP() << "mkdtemp failed";
    const std::string path = std::string(tmp) + "/main10.hevc";
    const std::string enc =
        ffmpeg +
        " -y -hide_banner -loglevel error -f lavfi -i "
        "testsrc2=size=320x240:rate=30 -frames:v 10 -c:v libx265 "
        "-pix_fmt yuv420p10le -preset ultrafast -x265-params "
        "keyint=10:min-keyint=10:bframes=0:log-level=error -f hevc " +
        path + " >/dev/null 2>&1";
    if (::system(enc.c_str()) != 0)
        GTEST_SKIP() << "x265 10-bit encode unavailable";

    std::vector<uint8_t> stream;
    if (FILE* f = ::fopen(path.c_str(), "rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = ::fread(buf, 1, sizeof(buf), f)) > 0)
            stream.insert(stream.end(), buf, buf + n);
        ::fclose(f);
    }
    ASSERT_FALSE(stream.empty());

    const auto direct =
        decode_with("cuvid", "hevc", stream.data(), stream.size());
    const auto ref =
        decode_with("ff-hevc", "hevc", stream.data(), stream.size());
    if (direct.empty())
        GTEST_SKIP() << "direct NVDEC has no 10-bit session on this "
                        "machine/driver";
    ASSERT_FALSE(ref.empty()) << "software hevc reference missing";
    ASSERT_FALSE(direct.front().format == UCODEC_FMT_NONE);
    EXPECT_EQ(UCODEC_FMT_P010, direct.front().format)
        << "10-bit NVDEC must deliver the P010 public face";
    compare_frames(direct, ref, "hevc10");
}

/* Same face for VP9 Profile2 (10-bit 4:2:0) on drivers that expose
 * VAProfileVP9Profile2-equivalent NVDEC support; B-frame-free for the
 * timestamp-order reason above (VP9 has no B frames at all). */
TEST(CuvidCrossval, Vp9Profile2DecodePixelExact) {
    std::string ffmpeg = "ffmpeg";
    if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
    if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0)
        GTEST_SKIP() << "ffmpeg CLI unavailable";
    char tmp[] = "/tmp/uc-e5d-nv9-XXXXXX";
    if (!::mkdtemp(tmp)) GTEST_SKIP() << "mkdtemp failed";
    const std::string path = std::string(tmp) + "/p2.ivf";
    const std::string enc =
        ffmpeg +
        " -y -hide_banner -loglevel error -f lavfi -i "
        "testsrc2=size=320x240:rate=30 -frames:v 10 -c:v libvpx-vp9 "
        "-pix_fmt yuv420p10le -deadline good -cpu-used 4 -g 10 -f ivf " +
        path + " >/dev/null 2>&1";
    if (::system(enc.c_str()) != 0)
        GTEST_SKIP() << "libvpx 10-bit encode unavailable";
    std::vector<uint8_t> stream;
    if (FILE* f = ::fopen(path.c_str(), "rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = ::fread(buf, 1, sizeof(buf), f)) > 0)
            stream.insert(stream.end(), buf, buf + n);
        ::fclose(f);
    }
    ASSERT_FALSE(stream.empty());
    const auto direct =
        decode_with("cuvid", "vp9", stream.data(), stream.size());
    const auto ref =
        decode_with("ff-vp9", "vp9", stream.data(), stream.size());
    if (direct.empty())
        GTEST_SKIP() << "direct NVDEC has no VP9 Profile2 session on this "
                        "machine/driver";
    ASSERT_FALSE(ref.empty()) << "software vp9 reference missing";
    EXPECT_EQ(UCODEC_FMT_P010, direct.front().format)
        << "10-bit NVDEC must deliver the P010 public face";
    compare_frames(direct, ref, "vp9p2");
}

/* Out-of-contract shapes (4:2:2/4:4:4, 12-bit) must surface
 * UCODEC_ERR_UNSUPPORTED through the public API - the sequence callback
 * refusal used to leave cuvidParseVideoData at CUDA_SUCCESS, so callers
 * saw OK with zero frames (a silent drop). */
TEST(CuvidCrossval, OutOfContractChromaIsUnsupported) {
    std::string ffmpeg = "ffmpeg";
    if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
    if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0)
        GTEST_SKIP() << "ffmpeg CLI unavailable";
    char tmp[] = "/tmp/uc-e5d-nv422-XXXXXX";
    if (!::mkdtemp(tmp)) GTEST_SKIP() << "mkdtemp failed";
    const std::string path = std::string(tmp) + "/p422_10.hevc";
    const std::string enc =
        ffmpeg +
        " -y -hide_banner -loglevel error -f lavfi -i "
        "color=c=gray:s=320x240:r=30 -frames:v 4 -c:v libx265 "
        "-pix_fmt yuv422p10le -preset ultrafast -x265-params "
        "log-level=error -f hevc " + path + " >/dev/null 2>&1";
    if (::system(enc.c_str()) != 0)
        GTEST_SKIP() << "x265 4:2:2 10-bit encode unavailable";
    std::vector<uint8_t> stream;
    if (FILE* f = ::fopen(path.c_str(), "rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = ::fread(buf, 1, sizeof(buf), f)) > 0)
            stream.insert(stream.end(), buf, buf + n);
        ::fclose(f);
    }
    ASSERT_FALSE(stream.empty());

    ucodec_dec_config cfg{};
    cfg.codec = "hevc";
    cfg.prefer_hw = 1;
    cfg.allow_sw_fallback = 0;
    cfg.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* dec = nullptr;
    if (ucodec_decoder_create(&cfg, &dec) != UCODEC_OK)
        GTEST_SKIP() << "no hardware decode session on this machine";
    if (ucodec_decoder_get_path(dec) != UCODEC_PATH_NVDEC) {
        ucodec_decoder_destroy(dec);
        GTEST_SKIP() << "direct NVDEC did not own the session";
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
        st = ucodec_decoder_decode(dec, au.data(), (int)au.size(), pts++);
        if (st != UCODEC_OK) break;
    }
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, st)
        << "4:2:2 must be declined, not silently dropped";
    EXPECT_EQ(0, cnt.frames);
    ucodec_decoder_destroy(dec);
}
