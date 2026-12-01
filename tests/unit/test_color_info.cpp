// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Colour description / HDR10 metadata tests (P1-6).
 *
 * The description is written by the encoder engines into the stream's
 * own headers (VUI / VP9 colour_config / AV1 sequence header + metadata
 * OBUs) and read back by the public decoder layer's bitstream tracker,
 * so a set -> encode -> decode -> get round trip exercises the whole
 * path without any engine API. Software paths only; the hardware legs
 * (VAAPI, NVENC) run the same assertions in their own gates. */
#include "test_util.h"

#include "parse/color_info.h"

#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace ucodec_test;

namespace {

constexpr int kWidth = 320;
constexpr int kHeight = 240;

ucodec_color_info sdr(int primaries, int transfer, int matrix, int range) {
    ucodec_color_info c{};
    c.primaries = primaries;
    c.transfer = transfer;
    c.matrix = matrix;
    c.range = range;
    return c;
}

/* BT.709 limited-range SDR, the common desktop description. */
ucodec_color_info bt709() { return sdr(1, 1, 1, 0); }

/* BT.2020 10-bit NCL + PQ-neutral HDR10 static metadata: the raw SEI /
 * metadata-OBU units the API documents. */
ucodec_color_info hdr10() {
    ucodec_color_info c = sdr(9, 16, 9, 0);
    c.mastering_display_present = 1;
    c.display_primaries_x[0] = 13250; /* G */
    c.display_primaries_y[0] = 34500;
    c.display_primaries_x[1] = 7500; /* B */
    c.display_primaries_y[1] = 3000;
    c.display_primaries_x[2] = 34000; /* R */
    c.display_primaries_y[2] = 16000;
    c.white_point_x = 15635;
    c.white_point_y = 16450;
    c.max_luminance = 10000000; /* 1000 cd/m^2 in 0.0001 units */
    c.min_luminance = 50;       /* 0.005 cd/m^2 */
    c.content_light_level_present = 1;
    c.max_content_light_level = 1000;
    c.max_pic_average_light_level = 400;
    return c;
}

struct Stream {
    ucodec_status set_status = UCODEC_ERR_INTERNAL;
    ucodec_status encode_status = UCODEC_ERR_INTERNAL;
    std::vector<Packet> packets;
};

Stream encode_stream(const char* codec, const ucodec_color_info* color,
                     bool request_key = false) {
    Stream s;
    ucodec_enc_config c{};
    c.codec = codec;
    c.width = kWidth;
    c.height = kHeight;
    c.fps = 30;
    c.bitrate = 1000000;
    c.low_latency = 1;
    c.prefer_hw = 0; /* software engines: machine-independent gate */
    c.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    if (ucodec_encoder_create(&c, &enc) != UCODEC_OK || !enc) return s;
    s.set_status = color ? ucodec_encoder_set_color_info(enc, color)
                         : UCODEC_OK;
    if (request_key && ucodec_encoder_request_keyframe(enc) != UCODEC_OK) {
        ucodec_encoder_destroy(enc);
        return s;
    }
    YuvFrame yuv;
    yuv.alloc(kWidth, kHeight);
    PacketSink sink;
    ucodec_status st = UCODEC_OK;
    for (int i = 0; i < 3 && st == UCODEC_OK; ++i) {
        yuv.fill(i);
        st = ucodec_encoder_encode_ram(enc, &yuv.frame, PacketSink::cb, &sink);
    }
    if (st == UCODEC_OK) st = ucodec_encoder_flush(enc, PacketSink::cb, &sink);
    s.encode_status = st;
    s.packets = std::move(sink.packets);
    ucodec_encoder_destroy(enc);
    return s;
}

ucodec_status decode_stream(const char* codec, const std::vector<Packet>& in,
                            ucodec_color_info* out) {
    ucodec_dec_config d{};
    d.codec = codec;
    d.prefer_hw = 0;
    d.allow_sw_fallback = 1;
    ucodec_decoder* dec = nullptr;
    if (ucodec_decoder_create(&d, &dec) != UCODEC_OK || !dec)
        return UCODEC_ERR_INTERNAL;
    FrameSink sink;
    ucodec_decoder_set_ram_cb(dec, FrameSink::cb, &sink);
    ucodec_status st = UCODEC_OK;
    for (const Packet& p : in) {
        st = ucodec_decoder_decode(dec, p.bytes.data(),
                                   static_cast<int>(p.bytes.size()), p.pts);
        if (st != UCODEC_OK) break;
    }
    if (st == UCODEC_OK) st = ucodec_decoder_flush(dec);
    if (st == UCODEC_OK) st = ucodec_decoder_get_color_info(dec, out);
    ucodec_decoder_destroy(dec);
    return st;
}

void expect_color_equal(const ucodec_color_info& want,
                        const ucodec_color_info& got) {
    EXPECT_EQ(want.primaries, got.primaries);
    EXPECT_EQ(want.transfer, got.transfer);
    EXPECT_EQ(want.matrix, got.matrix);
    EXPECT_EQ(want.range, got.range);
    EXPECT_EQ(want.mastering_display_present, got.mastering_display_present);
    if (want.mastering_display_present) {
        for (int i = 0; i < 3; ++i) {
            EXPECT_EQ(want.display_primaries_x[i], got.display_primaries_x[i]);
            EXPECT_EQ(want.display_primaries_y[i], got.display_primaries_y[i]);
        }
        EXPECT_EQ(want.white_point_x, got.white_point_x);
        EXPECT_EQ(want.white_point_y, got.white_point_y);
        EXPECT_EQ(want.max_luminance, got.max_luminance);
        EXPECT_EQ(want.min_luminance, got.min_luminance);
    }
    EXPECT_EQ(want.content_light_level_present,
              got.content_light_level_present);
    if (want.content_light_level_present) {
        EXPECT_EQ(want.max_content_light_level,
                  got.max_content_light_level);
        EXPECT_EQ(want.max_pic_average_light_level,
                  got.max_pic_average_light_level);
    }
}

void roundtrip(const char* codec, const ucodec_color_info& c) {
    const Stream s = encode_stream(codec, &c);
    ASSERT_EQ(UCODEC_OK, s.set_status) << codec;
    ASSERT_EQ(UCODEC_OK, s.encode_status) << codec;
    ASSERT_FALSE(s.packets.empty()) << codec;
    ucodec_color_info got{};
    ASSERT_EQ(UCODEC_OK, decode_stream(codec, s.packets, &got)) << codec;
    expect_color_equal(c, got);
}

} // namespace

TEST(ColorInfo, H264SdrRoundtrip) { roundtrip("h264", bt709()); }

TEST(ColorInfo, HevcSdrRoundtrip) {
    roundtrip("hevc", sdr(5, 6, 5, 1)); /* BT.601, full range */
}

TEST(ColorInfo, Vp9SdrRoundtrip) {
    roundtrip("vp9", sdr(9, 14, 9, 1)); /* BT.2020, full range */
}

TEST(ColorInfo, Av1SdrRoundtrip) {
    roundtrip("av1", sdr(7, 7, 7, 1)); /* SMPTE 240M, full range */
}

/* HDR10 static metadata: x265 (SEI) and SVT-AV1 (metadata OBUs) carry
 * it in-band. x264/libvpx cannot - the setter refuses the whole
 * description instead of dropping the HDR groups. */
TEST(ColorInfo, HevcHdr10Roundtrip) { roundtrip("hevc", hdr10()); }

TEST(ColorInfo, Av1Hdr10Roundtrip) { roundtrip("av1", hdr10()); }

TEST(ColorInfo, H264RefusesHdr10) {
    const ucodec_color_info hdr = hdr10();
    const Stream s = encode_stream("h264", &hdr);
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, s.set_status);
    /* The failed call left the session usable and description-free. */
    ASSERT_EQ(UCODEC_OK, s.encode_status);
    ucodec_color_info got{};
    ASSERT_EQ(UCODEC_OK, decode_stream("h264", s.packets, &got));
    EXPECT_EQ(2, got.primaries);
    EXPECT_EQ(2, got.transfer);
    EXPECT_EQ(2, got.matrix);
    EXPECT_EQ(0, got.range);
    EXPECT_EQ(0, got.mastering_display_present);
    EXPECT_EQ(0, got.content_light_level_present);
}

TEST(ColorInfo, Vp8RefusesAnyInBandDescription) {
    /* VP8 has no in-band colour configuration; even the common BT.709
     * triple is refused (the container carries it), the session stays
     * usable, and the decoder answers UNSUPPORTED for the stream. */
    const ucodec_color_info sdr709 = bt709();
    const Stream s = encode_stream("vp8", &sdr709);
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, s.set_status);
    ASSERT_EQ(UCODEC_OK, s.encode_status);
    ASSERT_FALSE(s.packets.empty());
    ucodec_color_info got{};
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              decode_stream("vp8", s.packets, &got));
}

TEST(ColorInfo, Vp9RefusesHdr10AndKeepsPreviousDescription) {
    /* SDR first, then an HDR call the engine cannot represent: the
     * previous description must stay in force (atomic failure). */
    ucodec_enc_config c{};
    c.codec = "vp9";
    c.width = kWidth;
    c.height = kHeight;
    c.fps = 30;
    c.bitrate = 1000000;
    c.low_latency = 1;
    c.prefer_hw = 0;
    c.allow_sw_fallback = 1;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &enc));
    const ucodec_color_info sdr2020 = sdr(9, 14, 9, 1);
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_color_info(enc, &sdr2020));
    const ucodec_color_info hdr = hdr10();
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_encoder_set_color_info(enc, &hdr));

    YuvFrame yuv;
    yuv.alloc(kWidth, kHeight);
    PacketSink sink;
    for (int i = 0; i < 2; ++i) {
        yuv.fill(i);
        ASSERT_EQ(UCODEC_OK,
                  ucodec_encoder_encode_ram(enc, &yuv.frame, PacketSink::cb,
                                            &sink));
    }
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_flush(enc, PacketSink::cb, &sink));
    ucodec_encoder_destroy(enc);

    ucodec_color_info got{};
    ASSERT_EQ(UCODEC_OK, decode_stream("vp9", sink.packets, &got));
    expect_color_equal(sdr2020, got);
}

TEST(ColorInfo, Vp9RefusesUnrepresentableTriple) {
    /* PQ transfer is not in VP9's colour_config enum; that description
     * cannot round-trip, so the call is refused. */
    const ucodec_color_info pq = sdr(9, 16, 9, 0);
    const Stream s = encode_stream("vp9", &pq);
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED, s.set_status);
    EXPECT_EQ(UCODEC_OK, s.encode_status);
}

TEST(ColorInfo, DefaultsReportUnspecified) {
    /* No setter call: every engine's natural VUI/sequence header must
     * decode as "unspecified / limited" and must not claim metadata. */
    for (const char* codec : {"h264", "hevc", "vp9", "av1"}) {
        const Stream s = encode_stream(codec, nullptr);
        ASSERT_EQ(UCODEC_OK, s.encode_status) << codec;
        ucodec_color_info got{};
        ASSERT_EQ(UCODEC_OK, decode_stream(codec, s.packets, &got)) << codec;
        EXPECT_EQ(2, got.primaries) << codec;
        EXPECT_EQ(2, got.transfer) << codec;
        EXPECT_EQ(2, got.matrix) << codec;
        EXPECT_EQ(0, got.range) << codec;
        EXPECT_EQ(0, got.mastering_display_present) << codec;
        EXPECT_EQ(0, got.content_light_level_present) << codec;
    }
}

TEST(ColorInfo, QueryBeforeHeadersIsUnsupported) {
    ucodec_dec_config d{};
    d.codec = "h264";
    d.prefer_hw = 0;
    ucodec_decoder* dec = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_decoder_create(&d, &dec));
    ucodec_color_info info{};
    EXPECT_EQ(UCODEC_ERR_UNSUPPORTED,
              ucodec_decoder_get_color_info(dec, &info));
    ucodec_decoder_destroy(dec);
}

TEST(ColorInfo, InvalidArguments) {
    ucodec_enc_config c{};
    c.codec = "h264";
    c.width = kWidth;
    c.height = kHeight;
    c.fps = 30;
    c.bitrate = 1000000;
    c.prefer_hw = 0;
    ucodec_encoder* enc = nullptr;
    ASSERT_EQ(UCODEC_OK, ucodec_encoder_create(&c, &enc));

    EXPECT_EQ(UCODEC_ERR_INVALID_ARG, ucodec_encoder_set_color_info(enc, nullptr));
    ucodec_color_info bad = bt709();
    bad.primaries = 0;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_color_info(enc, &bad));
    bad = bt709();
    bad.transfer = 256;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_color_info(enc, &bad));
    bad = bt709();
    bad.range = 2;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_color_info(enc, &bad));
    bad = hdr10();
    bad.display_primaries_x[0] = 70000;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_color_info(enc, &bad));
    bad = hdr10();
    bad.max_content_light_level = -1;
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_color_info(enc, &bad));

    /* A valid call still works after the refusals. */
    const ucodec_color_info ok = bt709();
    EXPECT_EQ(UCODEC_OK, ucodec_encoder_set_color_info(enc, &ok));
    /* ... but not after the first picture. */
    YuvFrame yuv;
    yuv.alloc(kWidth, kHeight);
    yuv.fill(0);
    PacketSink sink;
    ASSERT_EQ(UCODEC_OK,
              ucodec_encoder_encode_ram(enc, &yuv.frame, PacketSink::cb,
                                        &sink));
    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_encoder_set_color_info(enc, &ok));
    ucodec_encoder_destroy(enc);

    EXPECT_EQ(UCODEC_ERR_INVALID_ARG,
              ucodec_decoder_get_color_info(nullptr, nullptr));
}

TEST(ColorInfo, ColorInfoSurvivesKeyframeRequest) {
    /* set_color_info reopens an already-open engine session (x265, SVT,
     * libvpx); a keyframe request queued before it must survive. */
    for (const char* codec : {"hevc", "av1", "vp9"}) {
        const ucodec_color_info c = bt709();
        const Stream s = encode_stream(codec, &c, /*request_key=*/true);
        ASSERT_EQ(UCODEC_OK, s.set_status) << codec;
        ASSERT_EQ(UCODEC_OK, s.encode_status) << codec;
        ASSERT_FALSE(s.packets.empty()) << codec;
        EXPECT_EQ(1, s.packets.front().key) << codec;
    }
}

/* AV1 5.5.2: for the sRGB identity description (BT.709 primaries, sRGB
 * transfer, identity matrix) color_range and 4:4:4 subsampling are
 * inferred - they are not coded. A hand-built sequence header (no
 * encoder in the fleet offers identity matrix) must report range=1 and
 * must not consume a following syntax bit as the range. */
TEST(ColorInfo, Av1SrgbIdentityInfersFullRange) {
    struct Bits {
        std::vector<uint8_t> bytes;
        int bit = 0;
        void put(uint32_t v, int n) {
            for (int i = n - 1; i >= 0; --i) {
                if (bit == 0) bytes.push_back(0);
                if ((v >> i) & 1) bytes.back() |= 0x80 >> bit;
                bit = (bit + 1) & 7;
            }
        }
    } w;
    w.put(1, 3);  /* seq_profile = 1 (4:4:4) */
    w.put(0, 1);  /* still_picture */
    w.put(0, 1);  /* reduced_still_picture_header */
    w.put(0, 1);  /* timing_info_present_flag */
    w.put(0, 1);  /* initial_display_delay_present_flag */
    w.put(0, 5);  /* operating_points_cnt_minus_1 */
    w.put(0, 12); /* operating_point_idc[0] */
    w.put(0, 5);  /* seq_level_idx[0] = 0 (no seq_tier) */
    w.put(0, 4);  /* frame_width_bits_minus_1 */
    w.put(0, 4);  /* frame_height_bits_minus_1 */
    w.put(0, 1);  /* max_frame_width_minus_1 */
    w.put(0, 1);  /* max_frame_height_minus_1 */
    w.put(0, 1);  /* frame_id_numbers_present_flag */
    w.put(0, 1);  /* use_128x128_superblock */
    w.put(0, 1);  /* enable_filter_intra */
    w.put(0, 1);  /* enable_intra_edge_filter */
    w.put(0, 1);  /* enable_interintra_compound */
    w.put(0, 1);  /* enable_masked_compound */
    w.put(0, 1);  /* enable_warped_motion */
    w.put(0, 1);  /* enable_dual_filter */
    w.put(0, 1);  /* enable_order_hint */
    w.put(0, 1);  /* seq_choose_screen_content_tools */
    w.put(0, 1);  /* seq_force_screen_content_tools */
    w.put(0, 1);  /* enable_superres */
    w.put(0, 1);  /* enable_cdef */
    w.put(0, 1);  /* enable_restoration */
    w.put(0, 1);  /* high_bitdepth */
    w.put(1, 1);  /* color_description_present_flag */
    w.put(1, 8);  /* colour_primaries = BT.709 */
    w.put(13, 8); /* transfer_characteristics = sRGB */
    w.put(0, 8);  /* matrix_coefficients = identity */

    /* OBU_SEQUENCE_HEADER with obu_has_size_field. */
    std::vector<uint8_t> obu;
    obu.push_back(0x0a);
    obu.push_back(static_cast<uint8_t>(w.bytes.size()));
    obu.insert(obu.end(), w.bytes.begin(), w.bytes.end());

    ucodec::parse::ColorInfoTracker t("av1");
    t.feed(obu.data(), static_cast<int>(obu.size()));
    ASSERT_TRUE(t.has_info());
    EXPECT_EQ(1, t.info().primaries);
    EXPECT_EQ(13, t.info().transfer);
    EXPECT_EQ(0, t.info().matrix);
    EXPECT_EQ(1, t.info().range);
}
