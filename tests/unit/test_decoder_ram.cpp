// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Decoder RAM tests: known stream in -> exact frames out, plus corrupt
 * input robustness and the consecutive-error state machine. The hevc
 * shape/EOF blocks (0.3.2) pin the libde265 direct engine: display
 * order survives EOS with every frame delivered, and stream shapes
 * outside the 4:2:0 8/10-bit face fail honestly instead of answering
 * OK with zero frames. */
#include "test_util.h"
#include "corpus_gen.h"

#include <gtest/gtest.h>

using namespace ucodec_test;

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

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

bool read_file(const std::string& path, std::vector<uint8_t>* out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out->resize(n > 0 ? static_cast<size_t>(n) : 0);
    const bool ok = n <= 0 || std::fread(out->data(), 1, out->size(), f) ==
                                 out->size();
    std::fclose(f);
    return ok;
}

/* first_slice_segment_in_pic_flag is the MSB of the first RBSP byte
 * after the 2-byte NAL header; an emulation-prevention pattern cannot
 * start before it, so the raw byte is safe to read. */
bool nal_starts_picture(const uint8_t* data, int size) {
    if (!data || size < 1 || ((data[0] >> 1) & 0x3f) > 31) return false;
    return size < 3 || (data[2] & 0x80) != 0;
}

/* ucodec_test::split_annexb() units still carry their start code. */
struct NalPayload {
    const uint8_t* data;
    int size;
};

NalPayload nal_payload(const ucodec_test::AnnexbView& nal) {
    int sc = 0;
    if (nal.size >= 4 && nal.data[0] == 0 && nal.data[1] == 0 &&
        nal.data[2] == 0 && nal.data[3] == 1) {
        sc = 4;
    } else if (nal.size >= 3 && nal.data[0] == 0 && nal.data[1] == 0 &&
               nal.data[2] == 1) {
        sc = 3;
    }
    return {nal.data + sc, nal.size - sc};
}

/* Group Annex-B NALs into access units: every VCL with the first-slice
 * flag starts one; leading parameter sets join the first AU. */
std::vector<std::vector<uint8_t>> split_access_units(
    const std::vector<uint8_t>& data) {
    static const uint8_t sc[4] = {0, 0, 0, 1};
    std::vector<std::vector<uint8_t>> aus;
    std::vector<uint8_t> pending;
    bool have_au = false;
    for (const auto& view : ucodec_test::split_annexb(data.data(), data.size())) {
        const NalPayload nal = nal_payload(view);
        if (nal_starts_picture(nal.data, nal.size)) {
            if (have_au) {
                aus.push_back(std::move(pending));
                pending.clear();
            }
            have_au = true;
        }
        pending.insert(pending.end(), sc, sc + 4);
        pending.insert(pending.end(), nal.data, nal.data + nal.size);
    }
    if (have_au || !pending.empty()) aus.push_back(std::move(pending));
    return aus;
}

/* H.264 AU grouping for the software-fallback shape: a new AU starts at
 * a VCL NAL with first_mb_in_slice == 0 (the MSB after the 1-byte NAL
 * header); leading parameter sets join the first picture's AU. Payloads
 * are re-prefixed with exactly one start code - re-prefixing a view that
 * already carries one produces an empty NAL, which is not a valid
 * parameter-set packet. */
std::vector<std::vector<uint8_t>> split_access_units_h264(
    const std::vector<uint8_t>& data) {
    static const uint8_t sc[4] = {0, 0, 0, 1};
    std::vector<std::vector<uint8_t>> aus;
    std::vector<uint8_t> cur;
    bool have_pic = false;
    for (const auto& view : ucodec_test::split_annexb(data.data(),
                                                      data.size())) {
        const NalPayload nal = nal_payload(view);
        if (nal.size < 1) continue;
        const int type = nal.data[0] & 0x1f;
        const bool vcl = type >= 1 && type <= 5;
        const bool first_slice =
            vcl && (nal.size < 2 || (nal.data[1] & 0x80) != 0);
        if (first_slice && have_pic) {
            aus.push_back(std::move(cur));
            cur.clear();
            have_pic = false;
        }
        cur.insert(cur.end(), sc, sc + 4);
        cur.insert(cur.end(), nal.data, nal.data + nal.size);
        if (vcl) have_pic = true;
    }
    if (!cur.empty()) aus.push_back(std::move(cur));
    return aus;
}

/* Build a minimal hvcC out of the first VPS/SPS/PPS NALs: the array
 * walk is what the session consumes, the 22 header bytes only carry
 * informational profile fields here. */
std::vector<uint8_t> build_hvcc(const std::vector<uint8_t>& annexb) {
    const uint8_t* vps = nullptr;
    const uint8_t* sps = nullptr;
    const uint8_t* pps = nullptr;
    int vps_size = 0, sps_size = 0, pps_size = 0;
    for (const auto& view : ucodec_test::split_annexb(annexb.data(),
                                                      annexb.size())) {
        const NalPayload nal = nal_payload(view);
        if (nal.size < 1) continue;
        const int type = (nal.data[0] >> 1) & 0x3f;
        if (type == 32 && !vps) {
            vps = nal.data;
            vps_size = nal.size;
        } else if (type == 33 && !sps) {
            sps = nal.data;
            sps_size = nal.size;
        } else if (type == 34 && !pps) {
            pps = nal.data;
            pps_size = nal.size;
        }
    }
    if (!vps || !sps || !pps) return {};
    std::vector<uint8_t> out(23, 0);
    out[0] = 1;    /* configurationVersion */
    out[21] = 0x03; /* lengthSizeMinusOne = 3 (4-byte NAL lengths) */
    out[22] = 3;   /* numOfArrays */
    auto add = [&out](int type, const uint8_t* data, int size) {
        out.push_back(static_cast<uint8_t>(0x80 | type)); /* completeness */
        out.push_back(0);
        out.push_back(1); /* numNalus */
        out.push_back(static_cast<uint8_t>(size >> 8));
        out.push_back(static_cast<uint8_t>(size & 0xff));
        out.insert(out.end(), data, data + size);
    };
    add(32, vps, vps_size);
    add(33, sps, sps_size);
    add(34, pps, pps_size);
    return out;
}

/* ---- P1-4 (TD-21): runtime chain continuation helpers --------------- */

/* Arms an injection env for the test body and clears it on every exit
 * path (an ASSERT return would otherwise leak it into later tests). */
struct ScopedEnvUnset {
    explicit ScopedEnvUnset(const char* name) : name_(name) {
        ::unsetenv(name_);
    }
    ~ScopedEnvUnset() { ::unsetenv(name_); }
    const char* name_;
};

ucodec_status decode_au(ucodec_decoder* d, const std::vector<uint8_t>& au,
                        int64_t pts) {
    return ucodec_decoder_decode(d, au.data(),
                                 static_cast<int>(au.size()), pts);
}

void feed_aus(ucodec_decoder* d, const std::vector<std::vector<uint8_t>>& aus,
              size_t from) {
    for (size_t i = from; i < aus.size(); ++i)
        ASSERT_EQ(UCODEC_OK, decode_au(d, aus[i], static_cast<int64_t>(i)))
            << "au " << i;
}

/* Sample-exact comparison: a chain continuation must not change the
 * pictures, their order, or their timestamps. */
void expect_same_frames(const ucodec_test::FrameSink& got,
                        const ucodec_test::FrameSink& ref,
                        const char* what) {
    ASSERT_EQ(ref.frames.size(), got.frames.size()) << what;
    for (size_t i = 0; i < ref.frames.size(); ++i) {
        const auto& a = got.frames[i];
        const auto& b = ref.frames[i];
        EXPECT_EQ(b.pts, a.pts) << what << ": frame " << i << " pts";
        EXPECT_EQ(b.format, a.format) << what << ": frame " << i << " format";
        EXPECT_EQ(b.width, a.width) << what << ": frame " << i << " width";
        EXPECT_EQ(b.height, a.height) << what << ": frame " << i << " height";
        for (int p = 0; p < 4; ++p) {
            ASSERT_EQ(b.planes[p].size(), a.planes[p].size())
                << what << ": frame " << i << " plane " << p;
            if (a.planes[p].empty()) continue;
            EXPECT_EQ(0, std::memcmp(a.planes[p].data(), b.planes[p].data(),
                                     a.planes[p].size()))
                << what << ": frame " << i << " plane " << p
                << " must be pixel-identical";
        }
    }
}

/* Minimal avcC out of the first AU's SPS/PPS (the ISO 14496-15 walk the
 * length-prefixed relay consumes). */
std::vector<uint8_t> build_avcc_h264(const std::vector<uint8_t>& first_au) {
    const uint8_t* sps = nullptr;
    const uint8_t* pps = nullptr;
    int sps_size = 0, pps_size = 0;
    for (const auto& view : ucodec_test::split_annexb(first_au.data(),
                                                      first_au.size())) {
        const NalPayload nal = nal_payload(view);
        if (nal.size < 1) continue;
        const int type = nal.data[0] & 0x1f;
        if (type == 7 && !sps) {
            sps = nal.data;
            sps_size = nal.size;
        } else if (type == 8 && !pps) {
            pps = nal.data;
            pps_size = nal.size;
        }
    }
    if (!sps || !pps || sps_size < 4) return {};
    std::vector<uint8_t> c;
    c.push_back(1);             /* configurationVersion */
    c.push_back(sps[1]);        /* profile_idc */
    c.push_back(sps[2]);        /* constraint flags */
    c.push_back(sps[3]);        /* level_idc */
    c.push_back(0xfc | 3);      /* lengthSizeMinusOne = 3 */
    c.push_back(0xe0 | 1);      /* numOfSequenceParameterSets = 1 */
    c.push_back(static_cast<uint8_t>(sps_size >> 8));
    c.push_back(static_cast<uint8_t>(sps_size & 0xff));
    c.insert(c.end(), sps, sps + sps_size);
    c.push_back(1);             /* numOfPictureParameterSets */
    c.push_back(static_cast<uint8_t>(pps_size >> 8));
    c.push_back(static_cast<uint8_t>(pps_size & 0xff));
    c.insert(c.end(), pps, pps + pps_size);
    return c;
}

/* One MP4 sample from an Annex-B AU: 4-byte big-endian length prefixes,
 * parameter sets removed (they live in the avcC extradata). */
std::vector<uint8_t> au_to_mp4_sample(const std::vector<uint8_t>& au) {
    std::vector<uint8_t> sample;
    for (const auto& view : ucodec_test::split_annexb(au.data(), au.size())) {
        const NalPayload nal = nal_payload(view);
        if (nal.size < 1) continue;
        const int type = nal.data[0] & 0x1f;
        if (type == 7 || type == 8) continue;
        const uint32_t n = static_cast<uint32_t>(nal.size);
        sample.push_back(static_cast<uint8_t>(n >> 24));
        sample.push_back(static_cast<uint8_t>(n >> 16));
        sample.push_back(static_cast<uint8_t>(n >> 8));
        sample.push_back(static_cast<uint8_t>(n));
        sample.insert(sample.end(), nal.data, nal.data + nal.size);
    }
    return sample;
}

/* The first AU split into its leading parameter-set packet and the
 * picture packet: the shape-refusal test needs the parameter sets to
 * arrive in an earlier, accepted packet so the replay prefix is
 * load-bearing for the replacement engine. */
void split_headers_and_picture(const std::vector<uint8_t>& au,
                               std::vector<uint8_t>* headers,
                               std::vector<uint8_t>* picture) {
    bool in_picture = false;
    for (const auto& view : ucodec_test::split_annexb(au.data(), au.size())) {
        const NalPayload nal = nal_payload(view);
        if (nal.size < 1) continue;
        const int type = nal.data[0] & 0x1f;
        if (type >= 1 && type <= 5) in_picture = true;
        std::vector<uint8_t>* dst = in_picture ? picture : headers;
        dst->insert(dst->end(), view.data, view.data + view.size);
    }
}

struct Shape {
    int bit_depth;
    int csp;
    const char* name;
};

const Shape kUnsupportedShapes[] = {
    {10, X265_CSP_I422, "hevc-422-10"},
    {10, X265_CSP_I444, "hevc-444-10"},
    {12, X265_CSP_I420, "hevc-420-12"},
};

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
        /* split gives NALs; OpenH264 reassembles NAL sequences into AUs
         * internally, so per-NAL feeding is a supported shape. */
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

/* ---- OpenH264 recoverable states and display-order PTS ------------ */

/* x264 bframes=3: AUs arrive in decode order while their PTS are the
 * pictures' display times (0,4,2,1,3,...). OpenH264 reorders to display
 * order and echoes each picture's own submission PTS; the last reorder
 * pictures only come out at EOS. Before the fix the first AU was grouped
 * with a duplicated start code, answered dsNoParamSets, and the engine
 * killed the session (public API decode -> SW_FAILED, one frame total). */
TEST(DecoderRam, H264BframesDisplayOrderPts) {
    const std::string path = ::testing::TempDir() + "ucodec-h264-bf3.264";
    std::vector<int64_t> au_pts;
    if (!ucodec_corpus::encode_x264(path, 320, 240, 30,
                                    "bframes=3:keyint=30", &au_pts)) {
        GTEST_SKIP() << "x264 encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const auto aus = split_access_units_h264(stream);
    ASSERT_EQ(30u, aus.size());
    ASSERT_EQ(aus.size(), au_pts.size())
        << "expected one x264 picture per access unit";

    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (size_t i = 0; i < aus.size(); ++i) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, aus[i].data(),
                                        static_cast<int>(aus[i].size()),
                                        au_pts[i]))
            << "AU " << i << " (decode order)";
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));

    ASSERT_EQ(aus.size(), fs.frames.size())
        << "EOS must deliver the reordered tail too";
    for (size_t i = 0; i < fs.frames.size(); ++i) {
        EXPECT_EQ(static_cast<int64_t>(i), fs.frames[i].pts)
            << "frame " << i << " must carry its own display PTS";
        EXPECT_EQ(320, fs.frames[i].width);
        EXPECT_EQ(240, fs.frames[i].height);
        EXPECT_EQ(UCODEC_FMT_YUV420P, fs.frames[i].format);
    }
    ucodec_decoder_destroy(d);
}

/* Parameter-set-less / damaged AUs are stream conditions, not session
 * failures: the engine must answer OK and stay usable, and a later IDR
 * with its parameter sets must recover full decoding. A first AU
 * without SPS/PPS makes OpenH264 answer dsNoParamSets - exactly the
 * state the old engine mapped to SW_FAILED. */
TEST(DecoderRam, H264VclOnlyLedgerDoesNotKillSession) {
    const std::string path = ::testing::TempDir() + "ucodec-h264-recover.264";
    std::vector<int64_t> au_pts;
    if (!ucodec_corpus::encode_x264(path, 160, 120, 12,
                                    "bframes=3:keyint=12", &au_pts)) {
        GTEST_SKIP() << "x264 encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const auto aus = split_access_units_h264(stream);
    ASSERT_EQ(12u, aus.size());

    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    /* AUs 1..N-1 start at a P/B slice: no parameter sets in-band. */
    for (size_t i = 1; i < aus.size(); ++i) {
        EXPECT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, aus[i].data(),
                                        static_cast<int>(aus[i].size()),
                                        au_pts[i]))
            << "VCL-only AU " << i << " must not fail the session";
    }
    /* A fresh IDR with its parameter sets followed by the full stream
     * must decode every picture again. */
    for (size_t i = 0; i < aus.size(); ++i) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, aus[i].data(),
                                        static_cast<int>(aus[i].size()),
                                        au_pts[i]))
            << "recovery AU " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ASSERT_EQ(aus.size(), fs.frames.size());
    for (size_t i = 0; i < fs.frames.size(); ++i)
        EXPECT_EQ(static_cast<int64_t>(i), fs.frames[i].pts);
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

TEST(DecoderRam, KnownVp8Keyframe) {
    /* Independent libvpx-encoded keyframe (not our encoder's output), so
     * this gate catches a wrong packet contract as well as a decoder
     * regression. The alias vp08 is the MP4/MKV tag form. */
    for (const char* codec : {"vp8", "vp08"}) {
        ucodec_decoder* d = make_dec(codec);
        ASSERT_NE(nullptr, d) << codec;
        ucodec_test::FrameSink fs;
        ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
        EXPECT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(
                      d, testvec::vp8_keyframe,
                      static_cast<int>(testvec::vp8_keyframe_len), 7))
            << codec;
        EXPECT_EQ(UCODEC_OK, ucodec_decoder_flush(d)) << codec;
        ASSERT_EQ(1u, fs.frames.size()) << codec;
        EXPECT_EQ(16, fs.frames[0].width) << codec;
        EXPECT_EQ(16, fs.frames[0].height) << codec;
        EXPECT_EQ(UCODEC_FMT_YUV420P, fs.frames[0].format) << codec;
        EXPECT_EQ(7, fs.frames[0].pts) << codec;
        ucodec_decoder_destroy(d);
    }
}

TEST(DecoderRam, Vp8GarbageThenKeyframeRecovers) {
    ucodec_decoder* d = make_dec("vp8");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    /* Below max_consecutive_errors: a damaged packet is counted, the
     * session stays live, and the next keyframe decodes normally. */
    uint8_t garbage[256];
    for (size_t i = 0; i < sizeof(garbage); ++i)
        garbage[i] = static_cast<uint8_t>((i * 37 + 11) & 0xff);
    for (int i = 0; i < 5; ++i) {
        const ucodec_status st =
            ucodec_decoder_decode(d, garbage, sizeof(garbage), i);
        EXPECT_TRUE(st == UCODEC_OK || st == UCODEC_ERR_SW_FAILED)
            << "garbage " << i << " st=" << st;
    }
    EXPECT_EQ(UCODEC_OK,
              ucodec_decoder_decode(d, testvec::vp8_keyframe,
                                    static_cast<int>(testvec::vp8_keyframe_len),
                                    5));
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(1u, fs.frames.size());
    if (!fs.frames.empty()) {
        EXPECT_EQ(5, fs.frames[0].pts);
    }
    ucodec_decoder_destroy(d);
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

/* ---- TD-14/P0-3b/P0-3d: display-time PTS on multi-frame packets ---- */

/* Low-latency session packets: one visible frame per packet, pts = i. */
std::vector<ucodec_test::Packet> encode_packets(const char* codec, int n) {
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* e = nullptr;
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK || !e) return {};
    YuvFrame yuv;
    yuv.alloc(320, 240);
    ucodec_test::PacketSink sink;
    for (int i = 0; i < n; ++i) {
        yuv.fill(i);
        yuv.frame.pts = i;
        if (ucodec_encoder_encode_ram(e, &yuv.frame, ucodec_test::PacketSink::cb,
                                      &sink) != UCODEC_OK) {
            ucodec_encoder_destroy(e);
            return {};
        }
    }
    if (ucodec_encoder_flush(e, ucodec_test::PacketSink::cb, &sink) !=
        UCODEC_OK) {
        ucodec_encoder_destroy(e);
        return {};
    }
    ucodec_encoder_destroy(e);
    return sink.packets;
}

/* VP9 superframe framing (superframe_index in the VP9 bitstream: marker
 * 0b110 | (size_bytes-1)<<3 | (frames-1), the EXACT frame sizes, and the
 * marker echoed at the index head). Exact sizes verified against 59
 * libvpx-encoder superframes and 226 conformance files: the stored
 * sizes always sum to the data area. */
std::vector<uint8_t> vp9_superframe(const std::vector<uint8_t>& a,
                                    const std::vector<uint8_t>& b) {
    const size_t max_sz = std::max(a.size(), b.size());
    int width = 1;
    while (width < 4 && (static_cast<size_t>(1) << (8 * width)) <= max_sz)
        ++width;
    std::vector<uint8_t> out = a;
    out.insert(out.end(), b.begin(), b.end());
    const uint8_t marker =
        static_cast<uint8_t>(0xc0 | ((width - 1) << 3) | (2 - 1));
    out.push_back(marker);
    for (const std::vector<uint8_t>* f : {&a, &b})
        for (int j = 0; j < width; ++j)
            out.push_back(static_cast<uint8_t>(f->size() >> (8 * j)));
    out.push_back(marker);
    return out;
}

/* Superframes with several visible frames: every visible frame is
 * delivered and the k-th one carries pts + k. The libvpx decoder keeps
 * one output slot per call and silently returns only the last visible
 * frame of a superframe, so the engine must split the packet itself -
 * the frame count assertion is the regression gate for that. */
TEST(DecoderRam, Vp9SuperframeDeliversEveryVisibleFrame) {
    const auto pkts = encode_packets("vp9", 8);
    if (pkts.empty()) GTEST_SKIP() << "vp9 SW encoder not in build";
    ASSERT_GE(pkts.size(), 8u) << "low-latency vp9 emits one packet per frame";

    ucodec_decoder* d = make_dec("vp9");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (int i = 0; i < 4; ++i) {
        const std::vector<uint8_t> sf =
            vp9_superframe(pkts[static_cast<size_t>(2 * i)].bytes,
                           pkts[static_cast<size_t>(2 * i + 1)].bytes);
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, sf.data(),
                                                   static_cast<int>(sf.size()),
                                                   1000 * i))
            << "superframe " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);

    ASSERT_EQ(8u, fs.frames.size()) << "one output per visible subframe";
    for (size_t k = 0; k < fs.frames.size(); ++k) {
        /* pts = packet base + display index inside the packet */
        EXPECT_EQ(static_cast<int64_t>((k / 2) * 1000 + (k % 2)),
                  fs.frames[k].pts)
            << "frame " << k;
        EXPECT_EQ(320, fs.frames[k].width) << "frame " << k;
        EXPECT_EQ(240, fs.frames[k].height) << "frame " << k;
    }
}

/* show_existing_frame: the held picture is re-displayed in the current
 * packet's display slot, so it carries the displaying packet's pts (not
 * the held frame's). The picture itself must be the slot-0 holder
 * (frame 5). */
TEST(DecoderRam, Vp9ShowExistingUsesDisplayPts) {
    const auto pkts = encode_packets("vp9", 6);
    if (pkts.empty()) GTEST_SKIP() << "vp9 SW encoder not in build";
    ASSERT_GE(pkts.size(), 6u);

    ucodec_decoder* d = make_dec("vp9");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (int i = 0; i < 6; ++i)
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, pkts[static_cast<size_t>(i)].bytes.data(),
                                        static_cast<int>(
                                            pkts[static_cast<size_t>(i)].bytes.size()),
                                        i));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ASSERT_EQ(6u, fs.frames.size()) << "low-latency packets hide nothing";
    ASSERT_EQ(5, fs.frames[5].pts) << "one-frame packets keep their pts";

    /* 0x88 = frame_marker + profile 0 + show_existing_frame + slot 0.
     * Each packet re-displays the slot-0 picture under its own pts. */
    const uint8_t se = 0x88;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, &se, 1, 500));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, &se, 1, 700));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);

    ASSERT_EQ(8u, fs.frames.size());
    EXPECT_EQ(500, fs.frames[6].pts) << "show_existing carries the "
                                        "displaying packet's pts";
    EXPECT_EQ(700, fs.frames[7].pts);
    /* slot 0 holds frame 5 (each inter frame refreshes slot 0) */
    ASSERT_EQ(fs.frames[5].planes[0].size(), fs.frames[6].planes[0].size());
    EXPECT_EQ(0, std::memcmp(fs.frames[5].planes[0].data(),
                             fs.frames[6].planes[0].data(),
                             fs.frames[5].planes[0].size()))
        << "show_existing must re-display the held picture";
    EXPECT_EQ(0, std::memcmp(fs.frames[5].planes[0].data(),
                             fs.frames[7].planes[0].data(),
                             fs.frames[5].planes[0].size()));
}

/* dav1d multi-frame packets (TD-14/P0-3d): two temporal units in one
 * buffer carry one timestamp, so the engine steps the display ordinal -
 * first frame the packet pts, each further frame one tick. Frame
 * threading may delay the outputs to later calls; the timestamp value
 * is what classifies them. */
TEST(DecoderRam, Av1MultiFramePacketStepsPts) {
    const auto pkts = encode_packets("av1", 4);
    if (pkts.empty()) GTEST_SKIP() << "av1 SW encoder not in build";
    ASSERT_GE(pkts.size(), 4u);

    ucodec_decoder* d = make_dec("av1");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, pkts[0].bytes.data(),
                                               static_cast<int>(pkts[0].bytes.size()),
                                               0));
    /* dav1d takes one or more OBUs per send: concatenated temporal units
     * (each with its own temporal delimiter) are the multi-frame shape */
    std::vector<uint8_t> two = pkts[1].bytes;
    two.insert(two.end(), pkts[2].bytes.begin(), pkts[2].bytes.end());
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, two.data(),
                                               static_cast<int>(two.size()),
                                               100));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, pkts[3].bytes.data(),
                                               static_cast<int>(pkts[3].bytes.size()),
                                               103));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);

    ASSERT_EQ(4u, fs.frames.size());
    EXPECT_EQ(0, fs.frames[0].pts);
    EXPECT_EQ(100, fs.frames[1].pts) << "first frame of the packet";
    EXPECT_EQ(101, fs.frames[2].pts) << "second frame steps one tick";
    EXPECT_EQ(103, fs.frames[3].pts) << "following packet keeps its pts";
    for (const auto& f : fs.frames) {
        EXPECT_EQ(320, f.width);
        EXPECT_EQ(240, f.height);
    }
}

/* ---- TD-31: out-of-face delivery shapes refuse honestly ----------- */

namespace {

/* IVF blocks after the 32-byte file header (12-byte size/pts header). */
std::vector<std::vector<uint8_t>> ivf_blocks(const std::vector<uint8_t>& ivf) {
    std::vector<std::vector<uint8_t>> out;
    size_t off = 32;
    while (off + 12 <= ivf.size()) {
        const uint8_t* p = ivf.data() + off;
        const uint32_t sz = static_cast<uint32_t>(p[0]) |
                            (static_cast<uint32_t>(p[1]) << 8) |
                            (static_cast<uint32_t>(p[2]) << 16) |
                            (static_cast<uint32_t>(p[3]) << 24);
        if (off + 12 + sz > ivf.size()) break;
        out.emplace_back(ivf.data() + off + 12,
                         ivf.data() + off + 12 + sz);
        off += 12 + sz;
    }
    return out;
}

/* A stream shape outside the direct decode output face is a permanent
 * verdict (TD-31): honest UNSUPPORTED, no frame delivered, and the path
 * trail carries the engine detail plus the exhausted chain. A silent OK
 * with zero frames is exactly the bug this pins. */
void expect_shape_refusal(ucodec_decoder* d,
                          const std::vector<uint8_t>& packet) {
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_decoder_decode(d, packet.data(),
                                    static_cast<int>(packet.size()), 0));
    EXPECT_TRUE(fs.frames.empty())
        << "an out-of-face stream must not deliver frames";
    const std::string why = ucodec_decoder_get_path_reason(d);
    EXPECT_NE(std::string::npos,
              why.find("outside the direct decode contract"))
        << why;
    EXPECT_NE(std::string::npos, why.find("chain-exhausted(")) << why;
}

ucodec_decoder* make_dec_hw(const char* codec) {
    ucodec_dec_config c{};
    c.codec = codec;
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 8;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    return d;
}

} // namespace

/* libvpx decodes profile 1 (4:2:2/4:4:4) just fine, but the direct
 * delivery face is I420 only: the engine used to answer OK with zero
 * frames (a "healthy" session that can never deliver). It must say
 * UNSUPPORTED instead - on the forced-SW tail and after any P1-4 hop. */
TEST(DecoderRam, Vp9Profile1FailsHonestly) {
    const std::string path = ::testing::TempDir() + "ucodec-td31-p1.ivf";
    if (!ucodec_corpus::encode_vp9_ivf(path, 64, 64, 4, "g=4", false, false,
                                       true)) {
        GTEST_SKIP() << "vp9 SW encoder not in build";
    }
    std::vector<uint8_t> file;
    ASSERT_TRUE(read_file(path, &file));
    const auto blocks = ivf_blocks(file);
    ASSERT_FALSE(blocks.empty());

    ucodec_decoder* d = make_dec("vp9");
    ASSERT_NE(nullptr, d);
    expect_shape_refusal(d, blocks[0]);
    ucodec_decoder_destroy(d);

    /* Hardware preference: cuvid/VA refuse the profile on the packet
     * (CUVIDEOFORMAT has no VP9 profile, VA supports 0/2 only) and the
     * chain must land on the same terminal verdict, not a zero-frame
     * OK. SW-only builds exercise the tail directly. */
    d = make_dec_hw("vp9");
    ASSERT_NE(nullptr, d);
    expect_shape_refusal(d, blocks[0]);
    ucodec_decoder_destroy(d);
}

/* The I420 delivery gate must not overreach: profile 2 (4:2:0 10-bit)
 * is part of the public face and still delivers. */
TEST(DecoderRam, Vp9TenBit420StillDelivers) {
    const std::string path = ::testing::TempDir() + "ucodec-td31-p2.ivf";
    if (!ucodec_corpus::encode_vp9_ivf(path, 64, 64, 3, "g=3", true)) {
        GTEST_SKIP() << "vp9 SW encoder not in build";
    }
    std::vector<uint8_t> file;
    ASSERT_TRUE(read_file(path, &file));
    const auto blocks = ivf_blocks(file);
    ASSERT_EQ(3u, blocks.size());

    ucodec_decoder* d = make_dec("vp9");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (size_t i = 0; i < blocks.size(); ++i) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, blocks[i].data(),
                                        static_cast<int>(blocks[i].size()),
                                        static_cast<int64_t>(i)))
            << "frame " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);

    ASSERT_EQ(3u, fs.frames.size());
    for (const auto& f : fs.frames) {
        EXPECT_EQ(UCODEC_FMT_YUV420P10, f.format);
        EXPECT_EQ(64, f.width);
        EXPECT_EQ(64, f.height);
    }
}

/* dav1d decodes AV1 High profile (4:4:4) but the direct delivery face
 * is I420 only. Frame threading releases the keyframe only after a few
 * sends, so the test re-sends the same temporal unit until the engine
 * must refuse; the verdict is sticky once seen. */
TEST(DecoderRam, Av1FourFourFourFailsHonestly) {
    const std::vector<uint8_t> frame(
        testvec::av1_444_trial,
        testvec::av1_444_trial + testvec::av1_444_trial_len);
    auto expect_after_delay = [&frame](ucodec_decoder* d) {
        ucodec_test::FrameSink fs;
        ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
        ucodec_status st = UCODEC_OK;
        int sends = 0;
        for (; sends < 16; ++sends) {
            st = ucodec_decoder_decode(d, frame.data(),
                                       static_cast<int>(frame.size()), sends);
            if (st != UCODEC_OK) break;
        }
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, st)
            << "no refusal within 16 sends";
        EXPECT_LT(sends, 16);
        EXPECT_TRUE(fs.frames.empty())
            << "an out-of-face stream must not deliver frames";
        const std::string why = ucodec_decoder_get_path_reason(d);
        EXPECT_NE(std::string::npos,
                  why.find("outside the direct decode contract"))
            << why;
        EXPECT_NE(std::string::npos, why.find("chain-exhausted(")) << why;
        /* the verdict is permanent: the next send must not look OK */
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
                  ucodec_decoder_decode(d, frame.data(),
                                        static_cast<int>(frame.size()),
                                        1000));
        EXPECT_TRUE(fs.frames.empty());
    };

    ucodec_decoder* d = make_dec("av1");
    ASSERT_NE(nullptr, d);
    expect_after_delay(d);
    ucodec_decoder_destroy(d);

    /* Hardware preference: an NVDEC AV1 engine refuses non-4:2:0 at
     * the sequence callback or is not built; either way the session
     * ends on the dav1d gate. */
    d = make_dec_hw("av1");
    ASSERT_NE(nullptr, d);
    expect_after_delay(d);
    ucodec_decoder_destroy(d);
}

/* H.264 High 4:4:4: OpenH264 decodes it, but the direct session's face
 * is 8-bit 4:2:0. The SPS-header gate refuses the AU before OpenH264
 * sees it; on hardware the shape refusal hops here first (VA/cuvid
 * reject chroma_format_idc != 1). */
TEST(DecoderRam, H264High444FailsHonestly) {
    const std::string path = ::testing::TempDir() + "ucodec-td31-h444.264";
    if (!ucodec_corpus::encode_x264(path, 64, 64, 4, "bframes=0:keyint=4",
                                    nullptr, X264_CSP_I444)) {
        GTEST_SKIP() << "x264 encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const auto aus = split_access_units_h264(stream);
    ASSERT_FALSE(aus.empty());

    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    expect_shape_refusal(d, aus[0]);
    ucodec_decoder_destroy(d);

    /* The P1-4 chain leg: a hardware engine refuses the shape (cuvid's
     * sequence callback can lag one access unit; the parser needs the
     * next boundary), the hop lands on the software tail, and the
     * tail's gate is the terminal verdict - not a silent zero-frame
     * OK. */
    d = make_dec_hw("h264");
    ASSERT_NE(nullptr, d);
    const ucodec_path initial = ucodec_decoder_get_path(d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    ucodec_status st = UCODEC_OK;
    size_t fed = 0;
    for (; fed < aus.size() && st == UCODEC_OK; ++fed)
        st = decode_au(d, aus[fed], static_cast<int64_t>(fed));
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, st)
        << "the hardware chain must refuse within the stream";
    EXPECT_LT(fed, aus.size());
    EXPECT_TRUE(fs.frames.empty())
        << "an out-of-face stream must not deliver frames";
    const std::string why = ucodec_decoder_get_path_reason(d);
    EXPECT_NE(std::string::npos,
              why.find("outside the direct decode contract"))
        << why;
    EXPECT_NE(std::string::npos, why.find("chain-exhausted(")) << why;
    if (initial == UCODEC_PATH_SW) {
        EXPECT_EQ(std::string::npos, why.find("chain-continue("))
            << "no hardware engine came up: the refusal is the SW tail's";
    } else {
        EXPECT_NE(std::string::npos, why.find("run-unsupported("))
            << "the chain mode must record the hardware refusal";
    }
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

/* ---- P0-2: no-output watchdog ------------------------------------- */

/* A hw session that answers OK and delivers nothing used to stay silent
 * forever (cuvid latch under GPU contention: thousands of packets, zero
 * frames, one error). UCODEC_INJECT_SILENT_DECODE makes the next N
 * decode calls answer OK with zero frames through the public API. After
 * 64 silent calls a hw session must rebuild on SW (or answer HW_FAILED
 * when fallback is denied) - never keep pretending. On SW-only machines
 * there is no hw path to watch: the injected calls answer OK and the
 * session keeps decoding afterwards. */
class InjectSilent : public ::testing::Test {
protected:
    void SetUp() override {
        setenv("UCODEC_INJECT_SILENT_DECODE", "64", 1);
    }
    void TearDown() override { unsetenv("UCODEC_INJECT_SILENT_DECODE"); }
};

TEST_F(InjectSilent, SilentHwSessionFallsBackToSw) {
    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 32;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    const ucodec_path initial = ucodec_decoder_get_path(d);

    int failures = 0;
    for (int i = 0; i < 64; ++i) {
        const ucodec_status st = ucodec_decoder_decode(
            d, testvec::h264_annexb, testvec::h264_annexb_len, 0);
        if (st != UCODEC_OK) ++failures;
    }

    if (initial == UCODEC_PATH_SW) {
        EXPECT_EQ(0, failures)
            << "the watchdog must not fire on a software session";
        EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
        ucodec_decoder_destroy(d);
        return;
    }
    /* 64th silent call: loud failure + rebuilt SW session. */
    EXPECT_EQ(1, failures) << "exactly the triggering packet reports";
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
    const char* why = ucodec_decoder_get_path_reason(d);
    ASSERT_NE(nullptr, why);
    EXPECT_NE(nullptr, std::strstr(why, "no-output-watchdog=64"))
        << "reason must name the watchdog, got: " << why;

    /* Injection window is exhausted; the SW session decodes the stream.
     * Feed per AU: OpenH264 consumes one access unit per call. */
    std::vector<uint8_t> blob(testvec::h264_annexb,
                              testvec::h264_annexb + testvec::h264_annexb_len);
    const auto aus = split_access_units_h264(blob);
    ASSERT_FALSE(aus.empty());
    for (const auto& au : aus) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, au.data(),
                                        static_cast<int>(au.size()), 1));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(5u, fs.frames.size());
    ucodec_decoder_destroy(d);
}

TEST_F(InjectSilent, SilentHwSessionWithoutFallbackFailsLoudly) {
    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 1;
    c.allow_sw_fallback = 0;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    const ucodec_status create = ucodec_decoder_create(&c, &d);
    if (create != UCODEC_OK) {
        /* no hw decode session on this machine/build: honest skip unless
         * the runner declared hardware present. */
        if (ucodec_test::hw_required("1"))
            GTEST_FAIL() << "UCODEC_REQUIRE_HW set but no hw session";
        GTEST_SKIP() << "no hardware decode session on this machine";
        return;
    }
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    int failures = 0;
    ucodec_status last = UCODEC_OK;
    for (int i = 0; i < 64; ++i) {
        last = ucodec_decoder_decode(d, testvec::h264_annexb,
                                     testvec::h264_annexb_len, 0);
        if (last != UCODEC_OK) ++failures;
    }
    EXPECT_EQ(1, failures) << "silence must surface exactly once";
    EXPECT_NE(UCODEC_OK, last);
    EXPECT_EQ(UCODEC_ERR_HW_FAILED, last);
    EXPECT_NE(nullptr, std::strstr(ucodec_decoder_get_path_reason(d),
                                   "no-output-watchdog=64"));
    /* No SW rebuild happened: the session stayed on the hw path. */
    EXPECT_NE(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
    ucodec_decoder_destroy(d);
}

/* ---- P1-4 (TD-21): runtime UNSUPPORTED continues the chain -------- */

/* The injection makes the session's first engine answer UNSUPPORTED on
 * its first packet without consuming it - the shape-refusal shape of a
 * driver that cannot serve this stream. The chain machine must continue
 * and the next engine must decode that same packet; output must match
 * the pure-software reference frame-for-frame. */
class InjectFirstUnsupported : public ::testing::Test {
protected:
    void SetUp() override {
        ::setenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED", "1", 1);
    }
    void TearDown() override {
        ::unsetenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    }
};

TEST_F(InjectFirstUnsupported, HwSessionContinuesChain) {
    std::vector<uint8_t> blob(testvec::h264_annexb,
                              testvec::h264_annexb + testvec::h264_annexb_len);
    const auto aus = split_access_units_h264(blob);
    ASSERT_FALSE(aus.empty());

    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 32;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    const ucodec_path initial = ucodec_decoder_get_path(d);

    const ucodec_status first = decode_au(d, aus[0], 0);
    /* armed once per session; the reference session below must not see it */
    ::unsetenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    if (initial == UCODEC_PATH_SW) {
        /* No hardware engine came up: the software slot is the chain
         * tail, so the refusal is honest and the session must not wedge. */
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, first);
        const std::string why = ucodec_decoder_get_path_reason(d);
        EXPECT_NE(std::string::npos, why.find("run-unsupported(")) << why;
        EXPECT_NE(std::string::npos, why.find("chain-exhausted(")) << why;
        ASSERT_EQ(UCODEC_OK, decode_au(d, aus[0], 0))
            << "the refusal was not consumed: the same packet decodes next";
    } else {
        EXPECT_EQ(UCODEC_OK, first)
            << "the next engine must decode the triggering packet";
        EXPECT_NE(initial, ucodec_decoder_get_path(d))
            << "the session must have continued the chain";
        const std::string why = ucodec_decoder_get_path_reason(d);
        EXPECT_NE(std::string::npos, why.find("run-unsupported(")) << why;
        EXPECT_NE(std::string::npos, why.find("chain-continue(")) << why;
    }
    feed_aus(d, aus, 1);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);

    /* Reference: same stream, same packetization, forced software. */
    ucodec_decoder* r = make_dec("h264");
    ASSERT_NE(nullptr, r);
    ucodec_test::FrameSink ref;
    ucodec_decoder_set_ram_cb(r, FrameSink::cb, &ref);
    feed_aus(r, aus, 0);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(r));
    ucodec_decoder_destroy(r);

    ASSERT_EQ(5u, ref.frames.size()) << "vector contains exactly 5 frames";
    expect_same_frames(fs, ref, "chain continuation");
}

/* Parameter sets in an earlier packet: the refusal happens on the
 * picture packet, so the replacement only decodes it if the accepted
 * prefix (SPS/PPS) is replayed into the fresh session. */
TEST(InjectUnsupportedHop, PrefixReplayCarriesParameterSets) {
    std::vector<uint8_t> blob(testvec::h264_annexb,
                              testvec::h264_annexb + testvec::h264_annexb_len);
    const auto aus = split_access_units_h264(blob);
    ASSERT_FALSE(aus.empty());
    std::vector<uint8_t> headers, picture;
    split_headers_and_picture(aus[0], &headers, &picture);
    ASSERT_FALSE(headers.empty()) << "first AU must carry SPS/PPS";
    ASSERT_FALSE(picture.empty());

    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 32;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    const ucodec_path initial = ucodec_decoder_get_path(d);
    if (initial == UCODEC_PATH_SW) {
        ucodec_decoder_destroy(d);
        UC_SKIP_NO_HW("1", "no hardware decode session for the hop leg");
    }

    /* Packet 1 (parameter sets only) is accepted and recorded as the
     * replay prefix; the injection arms for the picture packet. */
    ASSERT_EQ(UCODEC_OK, decode_au(d, headers, 0));
    ::setenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED", "1", 1);
    ASSERT_EQ(UCODEC_OK, decode_au(d, picture, 0))
        << "the replacement must decode the picture after the replay";
    ::unsetenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    EXPECT_NE(initial, ucodec_decoder_get_path(d));
    feed_aus(d, aus, 1);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);

    /* Reference: the same packetization on software. */
    ucodec_decoder* r = make_dec("h264");
    ASSERT_NE(nullptr, r);
    ucodec_test::FrameSink ref;
    ucodec_decoder_set_ram_cb(r, FrameSink::cb, &ref);
    ASSERT_EQ(UCODEC_OK, decode_au(r, headers, 0));
    ASSERT_EQ(UCODEC_OK, decode_au(r, picture, 0));
    feed_aus(r, aus, 1);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(r));
    ucodec_decoder_destroy(r);

    ASSERT_EQ(5u, ref.frames.size());
    expect_same_frames(fs, ref, "prefix replay");
}

/* Length-prefixed (MP4 sample + avcC) sessions convert before every
 * engine sees the packet; the hop must retry the converted elementary
 * packet, not the raw sample. */
TEST(InjectUnsupportedHop, LengthPrefixedHopRetriesConvertedSample) {
    const std::string path = ::testing::TempDir() + "ucodec-p14-lp.264";
    std::vector<int64_t> au_pts;
    if (!ucodec_corpus::encode_x264(path, 320, 240, 5, "bframes=0:keyint=30",
                                    &au_pts)) {
        GTEST_SKIP() << "x264 encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const auto aus = split_access_units_h264(stream);
    ASSERT_EQ(5u, aus.size());
    const std::vector<uint8_t> avcc = build_avcc_h264(aus[0]);
    ASSERT_FALSE(avcc.empty());
    std::vector<std::vector<uint8_t>> samples;
    for (const auto& au : aus) {
        samples.push_back(au_to_mp4_sample(au));
        ASSERT_FALSE(samples.back().empty());
    }

    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 1;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 32;
    c.output = UCODEC_OUTPUT_RAM;
    c.packet_format = UCODEC_PKTS_LENGTH_PREFIXED;
    c.extradata = avcc.data();
    c.extradata_size = static_cast<int>(avcc.size());
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    const ucodec_path initial = ucodec_decoder_get_path(d);

    ::setenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED", "1", 1);
    const ucodec_status first =
        ucodec_decoder_decode(d, samples[0].data(),
                              static_cast<int>(samples[0].size()), 0);
    ::unsetenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    if (initial == UCODEC_PATH_SW) {
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, first);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, samples[0].data(),
                                        static_cast<int>(samples[0].size()), 0));
    } else {
        EXPECT_EQ(UCODEC_OK, first);
        EXPECT_NE(initial, ucodec_decoder_get_path(d));
        EXPECT_NE(nullptr, std::strstr(ucodec_decoder_get_path_reason(d),
                                       "chain-continue("));
    }
    for (size_t i = 1; i < samples.size(); ++i)
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, samples[i].data(),
                                        static_cast<int>(samples[i].size()),
                                        static_cast<int64_t>(i)))
            << "sample " << i;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);

    /* Reference: the same length-prefixed stream, forced software. */
    ucodec_dec_config rc{};
    rc.codec = "h264";
    rc.prefer_hw = 0;
    rc.allow_sw_fallback = 1;
    rc.output = UCODEC_OUTPUT_RAM;
    rc.packet_format = UCODEC_PKTS_LENGTH_PREFIXED;
    rc.extradata = avcc.data();
    rc.extradata_size = static_cast<int>(avcc.size());
    ucodec_decoder* r = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&rc, &r));
    ucodec_test::FrameSink ref;
    ucodec_decoder_set_ram_cb(r, FrameSink::cb, &ref);
    for (size_t i = 0; i < samples.size(); ++i)
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(r, samples[i].data(),
                                        static_cast<int>(samples[i].size()),
                                        static_cast<int64_t>(i)))
            << "ref sample " << i;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(r));
    ucodec_decoder_destroy(r);

    ASSERT_EQ(5u, ref.frames.size());
    expect_same_frames(fs, ref, "length-prefixed hop");
}

/* allow_sw_fallback=0: the chain may still continue to another hardware
 * engine, but never to software; a chain that ends there must answer
 * UNSUPPORTED and leave the session in place. */
TEST(InjectUnsupportedPolicy, DeniedSoftwareFallbackNeverSwitches) {
    ScopedEnvUnset guard("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    std::vector<uint8_t> blob(testvec::h264_annexb,
                              testvec::h264_annexb + testvec::h264_annexb_len);
    const auto aus = split_access_units_h264(blob);
    ASSERT_FALSE(aus.empty());

    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 1;
    c.allow_sw_fallback = 0;
    c.max_consecutive_errors = 32;
    c.output = UCODEC_OUTPUT_RAM;
    ucodec_decoder* d = nullptr;
    if (ucodec_decoder_create(&c, &d) != UCODEC_OK) {
        if (ucodec_test::hw_required("1"))
            GTEST_FAIL() << "UCODEC_REQUIRE_HW set but no hw session";
        GTEST_SKIP() << "no hardware decode session on this machine";
        return;
    }
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    const ucodec_path initial = ucodec_decoder_get_path(d);
    ASSERT_NE(UCODEC_PATH_SW, initial);

    ::setenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED", "1", 1);
    const ucodec_status first = decode_au(d, aus[0], 0);
    const ucodec_path after = ucodec_decoder_get_path(d);
    const std::string why = ucodec_decoder_get_path_reason(d);
    if (after != initial) {
        /* A second hardware engine took over: hw->hw is allowed. */
        EXPECT_EQ(UCODEC_OK, first);
        EXPECT_NE(UCODEC_PATH_SW, after);
        EXPECT_NE(std::string::npos, why.find("chain-continue(")) << why;
    } else {
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, first);
        EXPECT_EQ(initial, after);
        EXPECT_NE(std::string::npos, why.find("run-unsupported(")) << why;
        EXPECT_NE(std::string::npos, why.find("software fallback denied"))
            << why;
        EXPECT_EQ(UCODEC_OK, decode_au(d, aus[0], 0))
            << "the refusal was not consumed: the engine still decodes";
    }
    ucodec_decoder_destroy(d);
}

/* A forced-software session starts on the chain tail: a refusal has no
 * successor, so it surfaces and the session must stay usable. */
TEST(InjectUnsupportedPolicy, SoftwareTailRefusesWithoutNextEngine) {
    ScopedEnvUnset guard("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    std::vector<uint8_t> blob(testvec::h264_annexb,
                              testvec::h264_annexb + testvec::h264_annexb_len);
    const auto aus = split_access_units_h264(blob);
    ASSERT_FALSE(aus.empty());

    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    ASSERT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));

    ::setenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED", "1", 1);
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, decode_au(d, aus[0], 0));
    EXPECT_EQ(UCODEC_PATH_SW, ucodec_decoder_get_path(d));
    const std::string why = ucodec_decoder_get_path_reason(d);
    EXPECT_NE(std::string::npos, why.find("run-unsupported(")) << why;
    EXPECT_NE(std::string::npos, why.find("chain-exhausted(")) << why;

    ASSERT_EQ(UCODEC_OK, decode_au(d, aus[0], 0));
    feed_aus(d, aus, 1);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(5u, fs.frames.size());
    ucodec_decoder_destroy(d);
}

/* Mid-stream refusal: once a frame reached the caller the session can no
 * longer rebuild losslessly, so the verdict is permanent (no hop, no
 * path change) - and the engine is not wedged by it either. */
TEST(InjectUnsupportedPolicy, RefusalAfterFirstFrameNeverRebuilds) {
    ScopedEnvUnset guard("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED");
    std::vector<uint8_t> blob(testvec::h264_annexb,
                              testvec::h264_annexb + testvec::h264_annexb_len);
    const auto aus = split_access_units_h264(blob);
    ASSERT_FALSE(aus.empty());

    ucodec_decoder* d = make_dec("h264");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    feed_aus(d, aus, 0);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ASSERT_EQ(5u, fs.frames.size());
    const ucodec_path before = ucodec_decoder_get_path(d);

    ::setenv("UCODEC_INJECT_FIRST_ENGINE_UNSUPPORTED", "1", 1);
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, decode_au(d, aus[0], 0));
    EXPECT_EQ(before, ucodec_decoder_get_path(d)) << "no rebuild mid-stream";
    const std::string why = ucodec_decoder_get_path_reason(d);
    EXPECT_NE(std::string::npos, why.find("frames already delivered"))
        << why;
    EXPECT_EQ(UCODEC_OK, decode_au(d, aus[1], 1))
        << "the session must keep decoding after the verdict";
    ucodec_decoder_destroy(d);
}

/* ---- 0.3.2: libde265 display-order EOF contract -------------------- */

/* Streams with a reorder tail used to lose the last display-order
 * picture at EOS: de265_get_next_picture() already releases the image,
 * and the explicit extra release popped the second of the two pictures
 * the EOS flush makes ready. 30 B-frame pictures must come out 30/30,
 * in display order (PTS strictly increasing, set-complete). */
TEST(DecoderRam, HevcReorderTailDeliversEveryFrameAtEos) {
    const std::string path =
        ::testing::TempDir() + "ucodec-hevc-reorder-8bit.265";
    std::vector<int64_t> au_pts;
    if (!ucodec_corpus::encode_x265(path, 64, 64, 30,
                                    "bframes=3:b-pyramid=1", 8,
                                    X265_CSP_I420, &au_pts)) {
        GTEST_SKIP() << "x265 8-bit encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const auto aus = split_access_units(stream);
    ASSERT_EQ(30u, aus.size());
    ASSERT_EQ(aus.size(), au_pts.size())
        << "expected one x265 picture per access unit";

    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (size_t i = 0; i < aus.size(); ++i) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, aus[i].data(),
                                        static_cast<int>(aus[i].size()),
                                        au_pts[i]))
            << "AU " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));

    ASSERT_EQ(aus.size(), fs.frames.size())
        << "EOS must not swallow the display-order tail";
    std::vector<int64_t> seen;
    for (size_t i = 0; i < fs.frames.size(); ++i) {
        seen.push_back(fs.frames[i].pts);
        EXPECT_EQ(UCODEC_FMT_YUV420P, fs.frames[i].format);
        if (i) {
            EXPECT_LT(fs.frames[i - 1].pts, fs.frames[i].pts)
                << "RAM frames must arrive in display order (frame " << i
                << ")";
        }
    }
    std::vector<int64_t> want = au_pts;
    std::sort(seen.begin(), seen.end());
    std::sort(want.begin(), want.end());
    EXPECT_EQ(want, seen) << "every PTS must be delivered exactly once";
    ucodec_decoder_destroy(d);
}

TEST(DecoderRam, HevcTenBit420ReorderTailDeliversEveryFrame) {
    const std::string path =
        ::testing::TempDir() + "ucodec-hevc-reorder-10bit.265";
    std::vector<int64_t> au_pts;
    if (!ucodec_corpus::encode_x265(path, 64, 64, 16,
                                    "bframes=3:b-pyramid=1", 10,
                                    X265_CSP_I420, &au_pts)) {
        GTEST_SKIP() << "x265 10-bit encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const auto aus = split_access_units(stream);
    ASSERT_EQ(16u, aus.size());
    ASSERT_EQ(aus.size(), au_pts.size());

    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (size_t i = 0; i < aus.size(); ++i) {
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, aus[i].data(),
                                        static_cast<int>(aus[i].size()),
                                        au_pts[i]))
            << "AU " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ASSERT_EQ(aus.size(), fs.frames.size());
    for (size_t i = 0; i < fs.frames.size(); ++i) {
        EXPECT_EQ(UCODEC_FMT_YUV420P10, fs.frames[i].format);
        if (i) {
            EXPECT_LT(fs.frames[i - 1].pts, fs.frames[i].pts);
        }
    }
    ucodec_decoder_destroy(d);
}

TEST(DecoderRam, HevcSingleFrameDeliversAtEos) {
    const std::string path =
        ::testing::TempDir() + "ucodec-hevc-one-frame.265";
    if (!ucodec_corpus::encode_x265(path, 64, 64, 1, "bframes=0", 8,
                                    X265_CSP_I420)) {
        GTEST_SKIP() << "x265 8-bit encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    ASSERT_EQ(UCODEC_OK,
              ucodec_decoder_decode(d, stream.data(),
                                    static_cast<int>(stream.size()), 0));
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ASSERT_EQ(1u, fs.frames.size());
    EXPECT_EQ(0, fs.frames[0].pts);
    ucodec_decoder_destroy(d);
}

/* ---- 0.3.2: unsupported HEVC shapes fail honestly ------------------ */

/* libde265 allocates 4:2:2 / 4:4:4 / 12-bit images, but the public RAM
 * face carries 4:2:0 8/10-bit only. The engine must say so: either
 * create refuses (hvcC known up front) or the first VCL decode fails -
 * never "OK, 0 frames, no error". */
TEST(DecoderRam, HevcUnsupportedShapesFailHonestly) {
    int exercised = 0;
    for (const Shape& shape : kUnsupportedShapes) {
        const std::string path =
            ::testing::TempDir() + "ucodec-" + shape.name + ".265";
        if (!ucodec_corpus::encode_x265(path, 64, 64, 5, "bframes=0",
                                        shape.bit_depth, shape.csp)) {
            continue; /* shape not built into this libx265 */
        }
        ++exercised;
        std::vector<uint8_t> stream;
        ASSERT_TRUE(read_file(path, &stream)) << shape.name;

        ucodec_decoder* d = make_dec("hevc");
        ASSERT_NE(nullptr, d) << shape.name
                              << " (Annex-B create may defer the shape)";
        ucodec_test::FrameSink fs;
        ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
        const ucodec_status st = ucodec_decoder_decode(
            d, stream.data(), static_cast<int>(stream.size()), 0);
        EXPECT_TRUE(st == UCODEC_ERR_UNSUPPORTED ||
                    st == UCODEC_ERR_SW_FAILED)
            << shape.name << ": status=" << st
            << " - OK here is the silent-zero-frame defect";
        EXPECT_EQ(0u, fs.frames.size()) << shape.name;
        const char* why = ucodec_decoder_get_path_reason(d);
        ASSERT_NE(nullptr, why) << shape.name;
        EXPECT_NE(nullptr, std::strstr(why, "output contract"))
            << shape.name << ": path reason must name the shape refusal, "
            << "got: " << why;
        ucodec_decoder_destroy(d);
    }
    if (!exercised) GTEST_SKIP() << "no unsupported shape buildable here";
}

/* A raw Annex-B session that starts mid-stream (no SPS/PPS received)
 * cannot know the shape; the first VCL must fail instead of answering
 * OK and never producing a picture. */
TEST(DecoderRam, HevcVclWithoutParameterSetsFailsHonestly) {
    const std::string path =
        ::testing::TempDir() + "ucodec-hevc-vcl-only.265";
    if (!ucodec_corpus::encode_x265(path, 64, 64, 5, "bframes=0", 8,
                                    X265_CSP_I420)) {
        GTEST_SKIP() << "x265 8-bit encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const auto aus = split_access_units(stream);
    ASSERT_GE(aus.size(), 2u);

    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    /* AU 1 is a P slice: no parameter sets in this packet and none
     * were received before. */
    const ucodec_status st = ucodec_decoder_decode(
        d, aus[1].data(), static_cast<int>(aus[1].size()), 1);
    EXPECT_TRUE(st == UCODEC_ERR_SW_FAILED || st == UCODEC_ERR_UNSUPPORTED)
        << "status=" << st
        << " - OK here is the silent-zero-frame defect";
    EXPECT_EQ(0u, fs.frames.size());
    ucodec_decoder_destroy(d);
}

/* Length-prefixed sessions know the shape from hvcC before any packet:
 * create itself must answer UNSUPPORTED. */
TEST(DecoderRam, HevcUnsupportedHvccRejectedAtCreate) {
    int exercised = 0;
    for (const Shape& shape : kUnsupportedShapes) {
        const std::string path =
            ::testing::TempDir() + "ucodec-" + shape.name + "-hvcc.265";
        if (!ucodec_corpus::encode_x265(path, 64, 64, 5, "bframes=0",
                                        shape.bit_depth, shape.csp)) {
            continue;
        }
        ++exercised;
        std::vector<uint8_t> stream;
        ASSERT_TRUE(read_file(path, &stream)) << shape.name;
        const std::vector<uint8_t> hvcc = build_hvcc(stream);
        ASSERT_FALSE(hvcc.empty()) << shape.name;

        ucodec_dec_config c{};
        c.codec = "hevc";
        c.prefer_hw = 0;
        c.allow_sw_fallback = 1;
        c.max_consecutive_errors = 8;
        c.output = UCODEC_OUTPUT_RAM;
        c.packet_format = UCODEC_PKTS_LENGTH_PREFIXED;
        c.extradata = hvcc.data();
        c.extradata_size = static_cast<int>(hvcc.size());
        ucodec_decoder* d = nullptr;
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, ucodec_decoder_create(&c, &d))
            << shape.name;
        EXPECT_EQ(nullptr, d) << shape.name;
    }
    if (!exercised) GTEST_SKIP() << "no unsupported shape buildable here";
}

/* The create-time gate must not overreach: 4:2:0 10-bit hvcC sessions
 * still come up (YUV420P10 face unchanged). */
TEST(DecoderRam, HevcTenBit420HvccCreateAccepted) {
    const std::string path =
        ::testing::TempDir() + "ucodec-hevc-420-10-hvcc.265";
    if (!ucodec_corpus::encode_x265(path, 64, 64, 5, "bframes=0", 10,
                                    X265_CSP_I420)) {
        GTEST_SKIP() << "x265 10-bit encoder unavailable";
    }
    std::vector<uint8_t> stream;
    ASSERT_TRUE(read_file(path, &stream));
    const std::vector<uint8_t> hvcc = build_hvcc(stream);
    ASSERT_FALSE(hvcc.empty());

    ucodec_dec_config c{};
    c.codec = "hevc";
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    c.max_consecutive_errors = 8;
    c.output = UCODEC_OUTPUT_RAM;
    c.packet_format = UCODEC_PKTS_LENGTH_PREFIXED;
    c.extradata = hvcc.data();
    c.extradata_size = static_cast<int>(hvcc.size());
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    ASSERT_NE(nullptr, d);
    ucodec_decoder_destroy(d);
}

/* ---------------- P1-7: per-session decoder threads ---------------- */

namespace {

/* Feed every low-latency packet (one picture each) and drain. */
void feed_ll_packets(ucodec_decoder* d,
                     const std::vector<ucodec_test::Packet>& packets,
                     ucodec_test::FrameSink* fs) {
    ucodec_decoder_set_ram_cb(d, ucodec_test::FrameSink::cb, fs);
    for (size_t i = 0; i < packets.size(); ++i) {
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, packets[i].bytes.data(),
                                                   static_cast<int>(
                                                       packets[i].bytes.size()),
                                                   static_cast<int64_t>(i)))
            << "packet " << i;
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
}

/* Visible samples only. FrameSink copies whole strides, and the stride
 * padding past the picture width is not picture data: dav1d's picture
 * buffers are aligned to 128 and the bytes past the width depend on the
 * thread layout that produced them. */
void expect_same_visible_samples(
    const ucodec_test::FrameSink::Frame& a,
    const ucodec_test::FrameSink::Frame& b, const char* what) {
    EXPECT_EQ(b.pts, a.pts) << what << ": pts";
    EXPECT_EQ(b.format, a.format) << what << ": format";
    EXPECT_EQ(b.width, a.width) << what << ": width";
    EXPECT_EQ(b.height, a.height) << what << ": height";
    if (b.width != a.width || b.height != a.height || b.format != a.format)
        return;
    const int planes = ucodec_format_plane_count(a.format);
    const int sample = (a.format == UCODEC_FMT_YUV420P10 ||
                        a.format == UCODEC_FMT_P010) ? 2 : 1;
    for (int p = 0; p < planes && p < 4; ++p) {
        ASSERT_EQ(b.linesize[p], a.linesize[p]) << what << ": plane " << p;
        const int w = (p == 0 ? a.width : a.width / 2) * sample;
        const int h = p == 0 ? a.height : a.height / 2;
        ASSERT_GE(a.linesize[p], w) << what << ": plane " << p;
        for (int y = 0; y < h; ++y) {
            EXPECT_EQ(0, std::memcmp(a.planes[p].data() +
                                         static_cast<size_t>(y) * a.linesize[p],
                                     b.planes[p].data() +
                                         static_cast<size_t>(y) * b.linesize[p],
                                     static_cast<size_t>(w)))
                << what << ": plane " << p << " row " << y
                << " must hold identical samples";
        }
    }
}

void expect_same_visible_frames(const ucodec_test::FrameSink& got,
                                const ucodec_test::FrameSink& ref,
                                const char* what) {
    ASSERT_EQ(ref.frames.size(), got.frames.size()) << what;
    for (size_t i = 0; i < ref.frames.size(); ++i)
        expect_same_visible_samples(got.frames[i], ref.frames[i], what);
}

/* An HEVC stream with a B-pyramid (non-reference B pictures: where the
 * libde265 uninitialized read lives) and WPP entry points, as copied
 * access units in decode order. */
bool hevc_bpyramid_aus(std::vector<std::vector<uint8_t>>* aus) {
    char tmp[] = "/tmp/uc-p17-hevc-XXXXXX";
    if (!::mkdtemp(tmp)) return false;
    ucodec_corpus::register_temp_dir(tmp);
    const std::string path = std::string(tmp) + "/bpyramid.265";
    if (!ucodec_corpus::encode_x265(path, 128, 96, 40,
                                    "keyint=20:min-keyint=20:scenecut=0:"
                                    "bframes=3:b-pyramid=1:wpp=1",
                                    8)) {
        return false;
    }
    std::vector<uint8_t> stream;
    if (!read_file(path, &stream)) return false;
    *aus = split_access_units(stream);
    return !aus->empty();
}

void decode_aus_with_budget(
    const std::vector<std::vector<uint8_t>>& aus, int threads,
    ucodec_test::FrameSink* fs) {
    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, threads));
    ucodec_decoder_set_ram_cb(d, ucodec_test::FrameSink::cb, fs);
    for (size_t i = 0; i < aus.size(); ++i)
        ASSERT_EQ(UCODEC_OK, decode_au(d, aus[i], static_cast<int64_t>(i)))
            << "AU " << i;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    ucodec_decoder_destroy(d);
}

} // namespace

/* The budget is validated, engine-open-scoped and idempotent: range and
 * handle errors are INVALID_ARG, a session that already consumed a
 * packet (or a flush) can no longer change it, and the rebuilt session
 * decodes like a fresh one. */
TEST(DecoderRam, ThreadBudgetContract) {
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(nullptr, 2));

    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(d, -1));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(d, 257));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_set_threads(d, INT32_MAX));
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, 0)); /* the default */
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, 4));
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, 4)); /* idempotent */

    const auto pkts = encode_packets("hevc", 8);
    ASSERT_EQ(8u, pkts.size());
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, ucodec_test::FrameSink::cb, &fs);
    for (size_t i = 0; i < pkts.size(); ++i) {
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, pkts[i].bytes.data(),
                                                   static_cast<int>(
                                                       pkts[i].bytes.size()),
                                                   static_cast<int64_t>(i)));
        /* the budget is an open property: refused once feeding started */
        EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
                  ucodec_decoder_set_threads(d, static_cast<int>(i) + 2));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(pkts.size(), fs.frames.size());
    ucodec_decoder_destroy(d);
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(d, 2));

    /* A flush alone starts the session too. */
    ucodec_decoder* f = make_dec("hevc");
    ASSERT_NE(nullptr, f);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(f));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_set_threads(f, 2));
    ucodec_decoder_destroy(f);
}

/* Engines without a decoder thread knob keep the honest answer and a
 * fully usable session: OpenH264 here (its 2.3.1 threaded decode is
 * not reproducible, see src/sw/openh264_decoder.cpp), hardware engines
 * on machines that have them. */
TEST(DecoderRam, ThreadBudgetRefusedOnEnginesWithoutKnob) {
    const auto pkts = encode_packets("h264", 6);
    ASSERT_EQ(6u, pkts.size());

    ucodec_decoder* sw = make_dec("h264");
    ASSERT_NE(nullptr, sw);
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, ucodec_decoder_set_threads(sw, 4));
    ucodec_test::FrameSink sw_fs;
    feed_ll_packets(sw, pkts, &sw_fs);
    EXPECT_EQ(pkts.size(), sw_fs.frames.size());
    ucodec_decoder_destroy(sw);

    /* prefer_hw=1 follows the machine: a hardware session has no
     * library-side threads (UNSUPPORTED); without hardware the chain
     * lands on libde265, where the budget applies. */
    ucodec_decoder* hw = make_dec_hw("hevc");
    ASSERT_NE(nullptr, hw);
    const bool on_hardware = ucodec_decoder_get_path(hw) != UCODEC_PATH_SW;
    const ucodec_status st = ucodec_decoder_set_threads(hw, 4);
    if (on_hardware) {
        EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, st);
    } else {
        EXPECT_EQ(UCODEC_OK, st);
    }
    ucodec_decoder_destroy(hw);
}

/* libde265 opens its worker pool when the engine starts, so the budget
 * is observable as threads: 1 = no workers, n = n workers, capped at
 * libde265's own maximum of 32. A session without a budget runs
 * min(cpu, 4) workers (the throughput knee). The session budget
 * replaces the UCODEC_DEC_THREADS process override; 0 falls back to it. */
TEST(DecoderRam, HevcThreadBudgetStartsTheRequestedWorkers) {
    ScopedEnvUnset env("UCODEC_DEC_THREADS");
    const int base = task_count();
    ASSERT_GE(base, 1);

    ucodec_decoder* d = make_dec("hevc");
    ASSERT_NE(nullptr, d);
    const int engine_default = task_count() - base;
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 1;
    EXPECT_EQ(static_cast<int>(std::min<unsigned>(cores, 4u)),
              engine_default)
        << "the default budget is min(cpu, 4) workers";
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, 1));
    EXPECT_TRUE(wait_for_task_count(base)) << "budget 1 runs without workers";
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, 2));
    EXPECT_TRUE(wait_for_task_count(base + 2))
        << "budget n starts n workers";
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, 40));
    EXPECT_TRUE(wait_for_task_count(base + 32))
        << "libde265 caps the pool at 32";
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, 0));
    EXPECT_TRUE(wait_for_task_count(base + engine_default))
        << "budget 0 restores the engine default";
    ucodec_decoder_destroy(d);
    EXPECT_TRUE(wait_for_task_count(base)) << "destroy joins the worker pool";

    /* The process override still applies when the session says nothing,
     * and the session budget wins over it. */
    ::setenv("UCODEC_DEC_THREADS", "3", 1);
    ucodec_decoder* e = make_dec("hevc");
    ASSERT_NE(nullptr, e);
    EXPECT_TRUE(wait_for_task_count(base + 3)) << "UCODEC_DEC_THREADS override";
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(e, 2));
    EXPECT_TRUE(wait_for_task_count(base + 2)) << "the session budget wins";
    EXPECT_EQ(UCODEC_OK, ucodec_decoder_set_threads(e, 0));
    EXPECT_TRUE(wait_for_task_count(base + 3)) << "0 falls back to the override";
    ucodec_decoder_destroy(e);
}

/* Every budget decodes the same pictures: worker threads parallelise
 * libde265, they never change its output. Both sessions run with the
 * deterministic heap (HeapFillScope) because libde265 1.0.16 reads
 * uninitialized memory in B pictures and a worker pool makes those
 * recycled bytes vary run to run - that upstream read is not what this
 * test is about. */
TEST(DecoderRam, HevcThreadBudgetDoesNotChangePictures) {
    std::vector<std::vector<uint8_t>> aus;
    ASSERT_TRUE(hevc_bpyramid_aus(&aus)) << "x265 8-bit encoder unavailable";
    ucodec_test::HeapFillScope fill(255);
    ucodec_test::FrameSink one, four, dflt;
    decode_aus_with_budget(aus, 1, &one);
    decode_aus_with_budget(aus, 4, &four);
    decode_aus_with_budget(aus, 0, &dflt);
    ASSERT_EQ(aus.size(), one.frames.size());
    expect_same_frames(four, one, "4 workers");
    expect_same_frames(dflt, one, "default budget");
}

/* dav1d frame threads buffer pictures while they work; budget 1 decodes
 * inside the call that fed the packet - the latency-free shape for a
 * low-delay stream - and dav1d starts exactly n threads for n >= 1. */
TEST(DecoderRam, Av1ThreadBudgetSingleThreadDeliversInCall) {
    const auto pkts = encode_packets("av1", 12);
    if (pkts.empty()) GTEST_SKIP() << "av1 SW encoder not in build";
    const int base = task_count();
    ucodec_test::FrameSink ref;
    for (int budget : {1, 2, 4, 0}) {
        SCOPED_TRACE("budget " + std::to_string(budget));
        ucodec_decoder* d = make_dec("av1");
        ASSERT_NE(nullptr, d);
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, budget));
        if (base > 0 && budget > 0) {
            /* dav1d opens its threads with the context: n_threads = 1
             * is the calling thread alone, n >= 2 starts n threads. */
            EXPECT_TRUE(wait_for_task_count(
                base + (budget == 1 ? 0 : budget)))
                << "budget " << budget;
        }
        ucodec_test::FrameSink fs;
        ucodec_decoder_set_ram_cb(d, ucodec_test::FrameSink::cb, &fs);
        for (size_t i = 0; i < pkts.size(); ++i) {
            ASSERT_EQ(UCODEC_OK,
                      ucodec_decoder_decode(d, pkts[i].bytes.data(),
                                            static_cast<int>(
                                                pkts[i].bytes.size()),
                                            static_cast<int64_t>(i)))
                << "budget " << budget << " packet " << i;
            if (budget == 1) {
                EXPECT_EQ(i + 1, fs.frames.size())
                    << "budget 1 decodes inside the feeding call";
            }
        }
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
        EXPECT_EQ(pkts.size(), fs.frames.size()) << "budget " << budget;
        if (ref.frames.empty()) {
            ref = std::move(fs);
        } else {
            expect_same_visible_frames(fs, ref, "dav1d thread budget");
        }
        ucodec_decoder_destroy(d);
    }
    if (base > 0) {
        EXPECT_TRUE(wait_for_task_count(base));
    }
}

/* libvpx only parallelises tiles inside one picture, so every budget
 * yields the same frames in the same call. Its workers start with the
 * first picture and follow the stream's tiles (a 320x240 picture is one
 * tile: one worker whatever the budget), so the observable contract is
 * the bound itself: the calling thread included, libvpx never runs on
 * more threads than the budget asks for, and destroy releases them. */
TEST(DecoderRam, Vp9ThreadBudgetKeepsPicturesAndStaysBounded) {
    const auto pkts = encode_packets("vp9", 10);
    if (pkts.empty()) GTEST_SKIP() << "vp9 SW encoder not in build";
    const int base = task_count();
    ucodec_test::FrameSink ref;
    for (int budget : {1, 2, 4}) {
        SCOPED_TRACE("budget " + std::to_string(budget));
        ucodec_decoder* d = make_dec("vp9");
        ASSERT_NE(nullptr, d);
        ASSERT_EQ(UCODEC_OK, ucodec_decoder_set_threads(d, budget));
        ucodec_test::FrameSink fs;
        feed_ll_packets(d, pkts, &fs);
        EXPECT_EQ(pkts.size(), fs.frames.size());
        if (base > 0 && task_count() > 0) {
            EXPECT_LE(task_count() - base + 1, budget)
                << "threads including the calling thread";
        }
        if (ref.frames.empty()) {
            ref = std::move(fs);
        } else {
            expect_same_visible_frames(fs, ref, "libvpx thread budget");
        }
        ucodec_decoder_destroy(d);
        if (base > 0) {
            EXPECT_TRUE(wait_for_task_count(base)) << "destroy joins workers";
        }
    }
}

/* A packet libvpx rejects without an error detail (an inter frame with no
 * key frame in front of it) must answer UCODEC_ERR_SW_FAILED: the engine
 * used to concatenate vpx_codec_error_detail()'s NULL into its error
 * string and crash the process. */
TEST(DecoderRam, Vp9UndecodablePacketFailsWithoutCrash) {
    const auto pkts = encode_packets("vp9", 4);
    if (pkts.empty()) GTEST_SKIP() << "vp9 SW encoder not in build";
    ASSERT_GE(pkts.size(), 4u);
    ucodec_decoder* d = make_dec("vp9");
    ASSERT_NE(nullptr, d);
    ucodec_test::FrameSink fs;
    ucodec_decoder_set_ram_cb(d, ucodec_test::FrameSink::cb, &fs);
    EXPECT_EQ(UCODEC_ERR_SW_FAILED,
              ucodec_decoder_decode(d, pkts[3].bytes.data(),
                                    static_cast<int>(pkts[3].bytes.size()),
                                    3));
    EXPECT_EQ(0u, fs.frames.size());
    /* the session stays usable: the key frame still decodes */
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_decode(d, pkts[0].bytes.data(),
                                               static_cast<int>(
                                                   pkts[0].bytes.size()),
                                               0));
    EXPECT_FALSE(fs.frames.empty());
    ucodec_decoder_destroy(d);
}
