// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVDEC cross-validation on real hardware: the direct cuvid engine vs the
 * direct software reference (de265 / vpx-vp9), same input, pixel-exact.
 * Self-skips on machines/builds without NVDEC; the public-API
 * out-of-contract test covers the honest-refusal path. */
#include "corpus_gen.h"
#include "crossval_util.h"

#include "parse/color_info.h"
#include "parse/hevc_ps.h"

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

/* TD-04 corpus: the software SVT-AV1 encoder (a build dependency), one
 * public-API packet per temporal unit. Each packet is a low-overhead OBU
 * unit (temporal delimiter + optional sequence header + frame OBU), so
 * both direct engines see the same container AU shape and every picture
 * keeps its own PTS. */
std::vector<Packet> av1_packets(int depth) {
    ucodec_enc_config c{};
    c.codec = "av1";
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 2000000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    c.bit_depth = depth;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK) return {};
    PacketSink sink;
    bool ok = true;
    if (depth == 10) {
        Yuv10Frame yuv;
        yuv.alloc(c.width, c.height);
        for (int i = 0; i < 8 && ok; ++i) {
            yuv.fill(i);
            ok = ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                           &sink) == UCODEC_OK;
        }
    } else {
        YuvFrame yuv;
        yuv.alloc(c.width, c.height);
        for (int i = 0; i < 8 && ok; ++i) {
            yuv.fill(i);
            ok = ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb,
                                           &sink) == UCODEC_OK;
        }
    }
    if (ok)
        ok = ucodec_encoder_flush(e, PacketSink::cb, &sink) == UCODEC_OK;
    ucodec_encoder_destroy(e);
    return ok ? std::move(sink.packets) : std::vector<Packet>{};
}

/* Feed one packet per direct-engine decode call (the packet shape the
 * AV1 encoder emits). */
std::vector<FrameSink::Frame> decode_packets_with(
    const char* engine_id, const char* codec,
    const std::vector<Packet>& packets) {
    const ucodec::EngineDesc* ed = ucodec::find_engine(engine_id);
    if (!ed || !ed->create_decoder) return {};
    ucodec::DecConfig cfg;
    cfg.codec = codec;
    std::string reason;
    auto dec = ed->create_decoder(ed->id, cfg, ucodec::probe_cached(),
                                  &reason, nullptr);
    if (!dec) return {};
    FrameSink sink;
    ucodec::FrameCb cb{};
    cb.ram = FrameSink::cb;
    cb.user = &sink;
    for (const auto& p : packets) {
        if (dec->decode(p.bytes.data(), static_cast<int>(p.bytes.size()),
                        p.pts, cb) != UCODEC_OK)
            return {};
    }
    if (dec->flush(cb) != UCODEC_OK) return {};
    return sink.frames;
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

/* TD-04: AV1 through direct cuvid vs dav1d, pixel-exact. The corpus is
 * SW-encoded (SVT-AV1) so the evidence does not depend on an AV1 NVENC
 * encoder being present; the bitstream's sequence header is asserted
 * before the decode legs run. Main10 is the TD-04 shape; the 8-bit leg
 * pins the same path on its historic face. */
TEST(CuvidCrossval, Av1TenBitDecodePixelExact) {
    if (!nvdec_available("av1"))
        UC_SKIP_NO_HW("nv", "no NVDEC av1 on this machine/build");
    const auto packets = av1_packets(10);
    if (packets.empty()) GTEST_SKIP() << "SVT-AV1 10-bit encode unavailable";

    std::vector<uint8_t> stream;
    for (const auto& p : packets)
        stream.insert(stream.end(), p.bytes.begin(), p.bytes.end());
    ucodec::parse::Av1SequenceInfo seq;
    ASSERT_TRUE(ucodec::parse::parse_av1_sequence_header_obu(
        stream.data(), static_cast<int>(stream.size()), &seq))
        << "corpus has no AV1 sequence header";
    EXPECT_EQ(0, seq.seq_profile) << "corpus must be AV1 Main profile";
    EXPECT_EQ(10, seq.bit_depth) << "corpus must declare 10-bit";

    const auto direct = decode_packets_with("cuvid", "av1", packets);
    const auto ref = decode_packets_with("dav1d", "av1", packets);
    if (direct.empty())
        UC_SKIP_NO_HW("nv", "direct NVDEC has no AV1 Main10 session on "
                             "this machine/driver");
    ASSERT_FALSE(ref.empty()) << "software av1 reference missing";
    ASSERT_FALSE(direct.front().format == UCODEC_FMT_NONE);
    EXPECT_EQ(UCODEC_FMT_P010, direct.front().format)
        << "10-bit NVDEC must deliver the P010 public face";
    compare_frames(direct, ref, "av1-10");
}

TEST(CuvidCrossval, Av1EightBitDecodePixelExact) {
    if (!nvdec_available("av1"))
        UC_SKIP_NO_HW("nv", "no NVDEC av1 on this machine/build");
    const auto packets = av1_packets(8);
    if (packets.empty()) GTEST_SKIP() << "SVT-AV1 8-bit encode unavailable";

    std::vector<uint8_t> stream;
    for (const auto& p : packets)
        stream.insert(stream.end(), p.bytes.begin(), p.bytes.end());
    ucodec::parse::Av1SequenceInfo seq;
    ASSERT_TRUE(ucodec::parse::parse_av1_sequence_header_obu(
        stream.data(), static_cast<int>(stream.size()), &seq))
        << "corpus has no AV1 sequence header";
    EXPECT_EQ(0, seq.seq_profile) << "corpus must be AV1 Main profile";
    EXPECT_EQ(8, seq.bit_depth) << "corpus must declare 8-bit";

    const auto direct = decode_packets_with("cuvid", "av1", packets);
    const auto ref = decode_packets_with("dav1d", "av1", packets);
    if (direct.empty())
        UC_SKIP_NO_HW("nv", "direct NVDEC has no AV1 8-bit session on "
                             "this machine/driver");
    ASSERT_FALSE(ref.empty()) << "software av1 reference missing";
    ASSERT_FALSE(direct.front().format == UCODEC_FMT_NONE);
    EXPECT_EQ(UCODEC_FMT_NV12, direct.front().format)
        << "8-bit NVDEC must deliver the NV12 public face";
    compare_frames(direct, ref, "av1-8");
}

/* The corpus must really carry the out-of-contract shape: the SPS is
 * parsed out of the stream, never trusted from the encoder call (a
 * silently 4:2:0 corpus would let this test pass for the wrong reason).
 * x265 derives the profile from I422+10-bit on its own; the textual
 * profile name is not portable (the distro x265 3.5 parser rejects
 * "main422-10", which used to skip this whole test everywhere). */
bool hevc_sps_is_main422_10(const std::vector<uint8_t>& stream) {
    std::vector<ucodec::parse::RawNal> nals;
    if (!ucodec::parse::split_annexb(
            stream.data(), static_cast<int>(stream.size()), &nals))
        return false;
    ucodec::parse::HevcParamSets ps;
    for (const ucodec::parse::RawNal& n : nals) {
        if (n.size <= 2) continue;
        const int type = (n.data[0] >> 1) & 0x3f;
        if (type != 32 /* VPS */ && type != 33 /* SPS */ &&
            type != 34 /* PPS */)
            continue;
        std::vector<uint8_t> scratch;
        const int rbsp_size = n.size - 2;
        const uint8_t* rbsp =
            ucodec::parse::unescape_rbsp(n.data + 2, rbsp_size, &scratch);
        const int unescaped = scratch.empty()
                                  ? rbsp_size
                                  : static_cast<int>(scratch.size());
        ucodec::parse::BitReader rb(rbsp, unescaped);
        if (type == 32) ps.put_vps(&rb);
        else if (type == 34) ps.put_pps(&rb);
        else if (!ps.put_sps(&rb)) return false;
    }
    const ucodec::parse::HevcSps* sps = ps.sps(0);
    return sps && sps->ptl.profile_idc == 4 /* Main422-10 */ &&
           sps->chroma_format_idc == 2 && sps->bit_depth == 10 &&
           sps->bit_depth_chroma == 10;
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
    if (!ucodec_corpus::encode_x265(path, 320, 240, 4, "log-level=error",
                                    10, X265_CSP_I422))
        GTEST_SKIP() << "x265 4:2:2 10-bit encode unavailable";
    const std::vector<uint8_t> stream = read_file(path);
    ASSERT_FALSE(stream.empty());
    ASSERT_TRUE(hevc_sps_is_main422_10(stream))
        << "corpus must declare Main422-10 (profile_idc 4, 4:2:2, 10-bit)";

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
