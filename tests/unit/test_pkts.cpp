// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Packet-format glue tests (B2): UCODEC_PKTS_LENGTH_PREFIXED sessions
 * turn MP4/Matroska per-sample packets into decodable streams through
 * the codec row's bitstream filter, with the parameter sets supplied as
 * extradata - the shape a player's demuxer hands out. Machine-independent:
 * everything synthesizes from the software encoder's own Annex-B output,
 * which is exactly what a muxer would have stored. */
#include "test_util.h"

#include <cstring>
#include <vector>

#include <gtest/gtest.h>

using namespace ucodec_test;

namespace {

struct RawNal {
    const uint8_t* data; /* NAL unit WITHOUT its start code */
    int size;
    int type; /* h264: nal_type & 0x1f; hevc: (byte0 >> 1) & 0x3f */
};

/* Annex-B -> NAL list (payload pointers into the caller's buffer). */
std::vector<RawNal> split_nals(const uint8_t* annexb, size_t len,
                               bool hevc) {
    std::vector<RawNal> out;
    auto units = split_annexb(annexb, len);
    for (const auto& u : units) {
        /* strip the start code itself (3 or 4 bytes) */
        const uint8_t* p = u.data;
        size_t skip = 0;
        if (u.size >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1)
            skip = 4;
        else
            skip = 3;
        RawNal n;
        n.data = p + skip;
        n.size = u.size - static_cast<int>(skip);
        n.type = hevc ? ((n.data[0] >> 1) & 0x3f) : (n.data[0] & 0x1f);
        out.push_back(n);
    }
    return out;
}

void push_be16(std::vector<uint8_t>* v, uint16_t x) {
    v->push_back(static_cast<uint8_t>(x >> 8));
    v->push_back(static_cast<uint8_t>(x & 0xff));
}

void push_be32(std::vector<uint8_t>* v, uint32_t x) {
    v->push_back(static_cast<uint8_t>(x >> 24));
    v->push_back(static_cast<uint8_t>(x >> 16));
    v->push_back(static_cast<uint8_t>(x >> 8));
    v->push_back(static_cast<uint8_t>(x & 0xff));
}

/* Parameter sets out of the first packet (SPS=7/PPS=8, or VPS=32/SPS=33/
 * PPS=34) - the exact NALs a muxer moves into the record. */
std::vector<RawNal> param_sets(const std::vector<RawNal>& nals, bool hevc) {
    std::vector<RawNal> out;
    for (const auto& n : nals) {
        const bool is_param = hevc ? (n.type == 32 || n.type == 33 ||
                                      n.type == 34)
                                   : (n.type == 7 || n.type == 8);
        if (is_param) out.push_back(n);
    }
    return out;
}

/* One MP4 sample from the non-parameter NALs: 4-byte big-endian length
 * prefix per NAL, SPS/PPS removed (they live in extradata). */
std::vector<uint8_t> mp4_sample(const std::vector<RawNal>& nals, bool hevc) {
    std::vector<uint8_t> s;
    for (const auto& n : nals) {
        const bool is_param = hevc ? (n.type == 32 || n.type == 33 ||
                                      n.type == 34)
                                   : (n.type == 7 || n.type == 8);
        if (is_param) continue;
        push_be32(&s, static_cast<uint32_t>(n.size));
        s.insert(s.end(), n.data, n.data + n.size);
    }
    return s;
}

std::vector<uint8_t> make_avcc(const std::vector<RawNal>& nals) {
    const RawNal* sps = nullptr;
    const RawNal* pps = nullptr;
    for (const auto& n : nals) {
        if (n.type == 7 && !sps) sps = &n;
        if (n.type == 8 && !pps) pps = &n;
    }
    if (!sps || !pps) return {};
    std::vector<uint8_t> c;
    c.push_back(1); /* configurationVersion */
    c.push_back(sps->data[1]); /* profile_idc */
    c.push_back(sps->data[2]); /* constraint flags */
    c.push_back(sps->data[3]); /* level_idc */
    c.push_back(0xfc | 3);     /* lengthSizeMinusOne = 3 */
    c.push_back(0xe0 | 1);     /* numOfSequenceParameterSets = 1 */
    push_be16(&c, static_cast<uint16_t>(sps->size));
    c.insert(c.end(), sps->data, sps->data + sps->size);
    c.push_back(1); /* numOfPictureParameterSets */
    push_be16(&c, static_cast<uint16_t>(pps->size));
    c.insert(c.end(), pps->data, pps->data + pps->size);
    return c;
}

std::vector<uint8_t> make_hvcc(const std::vector<RawNal>& nals) {
    const RawNal* vps = nullptr;
    const RawNal* sps = nullptr;
    const RawNal* pps = nullptr;
    for (const auto& n : nals) {
        if (n.type == 32 && !vps) vps = &n;
        if (n.type == 33 && !sps) sps = &n;
        if (n.type == 34 && !pps) pps = &n;
    }
    if (!vps || !sps || !pps) return {};
    std::vector<uint8_t> c(23, 0);
    c[0] = 1;  /* configurationVersion */
    c[21] = 0xfc | 3; /* lengthSizeMinusOne = 3 (byte 21 in ISO hvcC) */
    c[22] = 3;       /* numOfArrays */
    const RawNal* arr[3] = {vps, sps, pps};
    for (const RawNal* n : arr) {
        c.push_back(static_cast<uint8_t>(0x80 | n->type)); /* complete flag */
        push_be16(&c, 1);
        push_be16(&c, static_cast<uint16_t>(n->size));
        c.insert(c.end(), n->data, n->data + n->size);
    }
    return c;
}

/* Software-encode `frames` synthetic frames; returns per-AU packets. */
std::vector<Packet> encode_samples(const char* codec, int frames) {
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
    if (ucodec_encoder_create(&c, &e) != UCODEC_OK) return {};
    YuvFrame yuv;
    yuv.alloc(320, 240);
    PacketSink sink;
    for (int i = 0; i < frames; ++i) {
        yuv.fill(i);
        ucodec_encoder_encode_ram(e, &yuv.frame, PacketSink::cb, &sink);
    }
    ucodec_encoder_flush(e, PacketSink::cb, &sink);
    ucodec_encoder_destroy(e);
    return std::move(sink.packets);
}

ucodec_dec_config lp_config(const char* codec, const std::vector<uint8_t>& xd) {
    ucodec_dec_config c{};
    c.codec = codec;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    c.output = UCODEC_OUTPUT_RAM;
    c.packet_format = UCODEC_PKTS_LENGTH_PREFIXED;
    c.extradata = xd.data();
    c.extradata_size = static_cast<int>(xd.size());
    return c;
}

} // namespace

TEST(Pkts, H264LengthPrefixedRoundTrip) {
    auto packets = encode_samples("h264", 5);
    ASSERT_EQ(5u, packets.size()) << "one packet per frame (low latency)";
    ASSERT_TRUE(packets[0].key);

    auto nals = split_nals(packets[0].bytes.data(), packets[0].bytes.size(),
                            /*hevc=*/false);
    auto xd = make_avcc(param_sets(nals, false));
    ASSERT_FALSE(xd.empty()) << "first packet carries SPS/PPS";

    ucodec_dec_config c = lp_config("h264", xd);
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);

    for (const auto& p : packets) {
        const auto nals_p =
            split_nals(p.bytes.data(), p.bytes.size(), false);
        const auto sample = mp4_sample(nals_p, false);
        ASSERT_FALSE(sample.empty());
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, sample.data(),
                                        static_cast<int>(sample.size()),
                                        p.pts));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(5u, fs.frames.size()) << "same count as Annex-B mode";
    if (!fs.frames.empty()) {
        EXPECT_EQ(320, fs.frames[0].width);
        EXPECT_EQ(240, fs.frames[0].height);
    }
    ucodec_decoder_destroy(d);
}

TEST(Pkts, HevcLengthPrefixedRoundTrip) {
    auto packets = encode_samples("hevc", 5);
    ASSERT_EQ(5u, packets.size());
    ASSERT_TRUE(packets[0].key);

    auto nals = split_nals(packets[0].bytes.data(), packets[0].bytes.size(),
                           /*hevc=*/true);
    auto xd = make_hvcc(param_sets(nals, true));
    ASSERT_FALSE(xd.empty()) << "first packet carries VPS/SPS/PPS";

    ucodec_dec_config c = lp_config("hevc", xd);
    ucodec_decoder* d = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d));
    FrameSink fs;
    ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
    for (const auto& p : packets) {
        const auto nals_p = split_nals(p.bytes.data(), p.bytes.size(), true);
        const auto sample = mp4_sample(nals_p, true);
        ASSERT_FALSE(sample.empty());
        ASSERT_EQ(UCODEC_OK,
                  ucodec_decoder_decode(d, sample.data(),
                                        static_cast<int>(sample.size()),
                                        p.pts));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
    EXPECT_EQ(5u, fs.frames.size());
    if (!fs.frames.empty()) {
        EXPECT_EQ(320, fs.frames[0].width);
        EXPECT_EQ(240, fs.frames[0].height);
    }
    ucodec_decoder_destroy(d);
}

TEST(Pkts, Vp9Av1PassThroughBothModes) {
    /* vp9/av1 samples already are the elementary form: the length-
     * prefixed mode must behave exactly like the default one, with no
     * extradata requirement. */
    struct Vec {
        const char* codec;
        const unsigned char* data;
        unsigned len;
    };
    const Vec vecs[] = {
        {"vp9", testvec::vp9_hw_trial, testvec::vp9_hw_trial_len},
        {"av1", testvec::av1_hw_trial, testvec::av1_hw_trial_len},
    };
    for (const auto& v : vecs) {
        for (int fmt = 0; fmt <= 1; ++fmt) {
            ucodec_dec_config c{};
            c.codec = v.codec;
            c.prefer_hw = 0;
            c.allow_sw_fallback = 1;
            c.output = UCODEC_OUTPUT_RAM;
            c.packet_format = fmt;
            ucodec_decoder* d = nullptr;
            ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d))
                << v.codec << " fmt=" << fmt;
            FrameSink fs;
            ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
            EXPECT_EQ(UCODEC_OK,
                      ucodec_decoder_decode(d, v.data,
                                             static_cast<int>(v.len), 0))
                << v.codec << " fmt=" << fmt;
            EXPECT_EQ(UCODEC_OK, ucodec_decoder_flush(d));
            EXPECT_GE(fs.frames.size(), 1u) << v.codec << " fmt=" << fmt;
            ucodec_decoder_destroy(d);
        }
    }
}

TEST(Pkts, ConfigRejections) {
    ucodec_decoder* d = nullptr;

    /* unknown packet_format value */
    ucodec_dec_config c{};
    c.codec = "h264";
    c.prefer_hw = 0;
    c.output = UCODEC_OUTPUT_RAM;
    c.packet_format = 2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
    EXPECT_EQ(nullptr, d);

    /* length-prefixed h264 without extradata */
    c = lp_config("h264", {});
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_decoder_create(&c, &d));
    EXPECT_EQ(nullptr, d);

    /* Garbage extradata: h264_mp4toannexb only warns at init ("SPS NALU
     * missing or invalid") and accepts the session - so the honest
     * contract is a create that succeeds and a stream that decodes to
     * zero frames (no parameter sets exist anywhere). The blob must
     * outlive the create call: config pointers are read, not retained. */
    const std::vector<uint8_t> junk(8, 0);
    c = lp_config("h264", junk);
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&c, &d)) <<
        "bsf accepts malformed extradata with a warning";
    ASSERT_NE(nullptr, d);
    {
        /* one real sample, parameter sets stripped (they are nowhere) */
        auto packets = encode_samples("h264", 1);
        ASSERT_EQ(1u, packets.size());
        const auto nals = split_nals(packets[0].bytes.data(),
                                     packets[0].bytes.size(), false);
        const auto sample = mp4_sample(nals, false);
        ASSERT_FALSE(sample.empty());
        FrameSink fs;
        ucodec_decoder_set_ram_cb(d, FrameSink::cb, &fs);
        const ucodec_status st = ucodec_decoder_decode(
            d, sample.data(), static_cast<int>(sample.size()), 0);
        EXPECT_EQ(UCODEC_ERR_INVALID_ARG, st)
            << "conversion refused: deferred config error, not decode health";
        EXPECT_EQ(0u, fs.frames.size()) << "no parameter sets, no frames";
    }
    ucodec_decoder_destroy(d);
}

/* ---------------- E3 bsf crossval ----------------
 * The direct MP4 -> Annex-B converter must produce byte-identical
 * output to the libavcodec h264/hevc_mp4toannexb filters for the same
 * extradata + samples (DESIGN-ENGINES decision: bit-exact gates). */
#include "parse/extradata.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
}

namespace {

struct BsfXval {
    AVBSFContext* ctx = nullptr;
    bool ok = false;
    bool init(const char* name, const std::vector<uint8_t>& xd) {
        const AVBitStreamFilter* f = av_bsf_get_by_name(name);
        if (!f) return false;
        if (av_bsf_alloc(f, &ctx) < 0 || !ctx) return false;
        AVCodecParameters* par = ctx->par_in;
        par->codec_id = std::strcmp(name, "hevc_mp4toannexb") == 0
                            ? AV_CODEC_ID_HEVC
                            : AV_CODEC_ID_H264;
        par->extradata =
            static_cast<uint8_t*>(av_memdup(xd.data(), xd.size()));
        par->extradata_size = static_cast<int>(xd.size());
        ok = av_bsf_init(ctx) >= 0;
        return ok;
    }
    bool convert(const std::vector<uint8_t>& sample,
                 std::vector<uint8_t>* out) {
        AVPacket* in = av_packet_alloc();
        av_new_packet(in, static_cast<int>(sample.size()));
        memcpy(in->data, sample.data(), sample.size());
        in->pts = 0;
        if (av_bsf_send_packet(ctx, in) < 0) {
            av_packet_free(&in);
            return false;
        }
        av_packet_free(&in);
        AVPacket* op = av_packet_alloc();
        const int err = av_bsf_receive_packet(ctx, op);
        if (err < 0) {
            av_packet_free(&op);
            return false;
        }
        out->assign(op->data, op->data + op->size);
        av_packet_free(&op);
        return true;
    }
    ~BsfXval() {
        if (ctx) av_bsf_free(&ctx);
    }
};

std::vector<uint8_t> direct_convert(const char* codec,
                                    const std::vector<uint8_t>& xd,
                                    const std::vector<uint8_t>& sample,
                                    bool* failed) {
    ucodec::parse::Mp4ToAnnexb lpc;
    const ucodec::parse::Mp4ToAnnexb::Family fam =
        std::strcmp(codec, "hevc") == 0
            ? ucodec::parse::Mp4ToAnnexb::Family::Hevc
            : ucodec::parse::Mp4ToAnnexb::Family::H264;
    EXPECT_TRUE(lpc.init(fam, xd.data(), static_cast<int>(xd.size())));
    std::vector<uint8_t> out;
    *failed = !lpc.convert(sample.data(), static_cast<int>(sample.size()),
                           &out);
    return out;
}

} // namespace

TEST(PktsBsfx, H264MatchesBsfByteExact) {
    auto packets = encode_samples("h264", 5);
    ASSERT_EQ(5u, packets.size());
    const auto nals0 =
        split_nals(packets[0].bytes.data(), packets[0].bytes.size(), false);
    auto xd = make_avcc(param_sets(nals0, false));
    ASSERT_FALSE(xd.empty());

    BsfXval bsf;
    ASSERT_TRUE(bsf.init("h264_mp4toannexb", xd));
    for (size_t i = 0; i < packets.size(); ++i) {
        const auto nals_p =
            split_nals(packets[i].bytes.data(), packets[i].bytes.size(),
                       false);
        auto sample = mp4_sample(nals_p, false);
        ASSERT_FALSE(sample.empty());
        std::vector<uint8_t> bsf_out, direct_out;
        const bool bsf_ok = bsf.convert(sample, &bsf_out);
        bool direct_failed = false;
        direct_out = direct_convert("h264", xd, sample, &direct_failed);
        ASSERT_EQ(bsf_ok, !direct_failed) << "packet " << i;
        ASSERT_TRUE(bsf_ok) << "packet " << i;
        ASSERT_EQ(bsf_out.size(), direct_out.size())
            << "packet " << i << ": size differs (bsf=" << bsf_out.size()
            << " direct=" << direct_out.size() << ")";
        if (i == 0) {
            { FILE* fp = fopen("/tmp/bsfx_bsf.bin", "wb");
              fwrite(bsf_out.data(), 1, bsf_out.size(), fp); fclose(fp); }
            { FILE* fp = fopen("/tmp/bsfx_direct.bin", "wb");
              fwrite(direct_out.data(), 1, direct_out.size(), fp); fclose(fp); }
        }
        ASSERT_EQ(0,
                  memcmp(bsf_out.data(), direct_out.data(), bsf_out.size()))
            << "packet " << i << ": bytes differ"
            << " (first diff at "
            << [&] {
                   for (size_t k = 0;
                        k < std::min(bsf_out.size(), direct_out.size());
                        ++k)
                       if (bsf_out[k] != direct_out[k]) return k;
                   return std::min(bsf_out.size(), direct_out.size());
               }()
            << ")";
    }
}

TEST(PktsBsfx, HevcMatchesBsfByteExact) {
    auto packets = encode_samples("hevc", 5);
    ASSERT_EQ(5u, packets.size());
    const auto nals0 =
        split_nals(packets[0].bytes.data(), packets[0].bytes.size(), true);
    auto xd = make_hvcc(param_sets(nals0, true));
    ASSERT_FALSE(xd.empty());

    BsfXval bsf;
    ASSERT_TRUE(bsf.init("hevc_mp4toannexb", xd));
    for (size_t i = 0; i < packets.size(); ++i) {
        const auto nals_p =
            split_nals(packets[i].bytes.data(), packets[i].bytes.size(),
                       true);
        auto sample = mp4_sample(nals_p, true);
        ASSERT_FALSE(sample.empty());
        std::vector<uint8_t> bsf_out, direct_out;
        const bool bsf_ok = bsf.convert(sample, &bsf_out);
        bool direct_failed = false;
        direct_out = direct_convert("hevc", xd, sample, &direct_failed);
        ASSERT_EQ(bsf_ok, !direct_failed) << "packet " << i;
        ASSERT_TRUE(bsf_ok) << "packet " << i;
        ASSERT_EQ(bsf_out.size(), direct_out.size())
            << "packet " << i << ": size differs (bsf=" << bsf_out.size()
            << " direct=" << direct_out.size() << ")";
        ASSERT_EQ(0,
                  memcmp(bsf_out.data(), direct_out.data(), bsf_out.size()))
            << "packet " << i << ": bytes differ";
    }
}
