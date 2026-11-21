// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* E2 cross-validation: the direct upstream SW engines (x264/x265
 * encode, vpx/dav1d decode) vs the FFEngine comparison adapters,
 * same input. Gate = bit-exact bitstreams (encode) / pixel-exact
 * planes + pts sequences (decode). Self-skips when either side is
 * unavailable (no SWDIRECT build, no comparison engine, or the codec
 * vector cannot be served). Helpers live in crossval_util.h. */
#include "crossval_util.h"

using namespace ucodec_test;
using namespace ucodec_crossval;

namespace {

ucodec::EncConfig sw_enc_cfg(const char* codec, bool low_latency) {
    ucodec::EncConfig c;
    c.codec = codec;
    c.width = 320;
    c.height = 240;
    c.fps = 30;
    c.bitrate = 800000;
    c.low_latency = low_latency;
    return c;
}

} // namespace

TEST(Dav1dCrossval, DecodePixelExact) {
    /* Both sides are dav1d underneath (the wrapper wraps dav1d too) -
     * the gate pins identical settings and identical delivery. */
    compare_frames(decode_with("dav1d", "av1", testvec::av1_hw_trial,
                               testvec::av1_hw_trial_len),
                   decode_with("ff-av1", "av1", testvec::av1_hw_trial,
                               testvec::av1_hw_trial_len));
}

TEST(VpxCrossval, DecodePixelExact) {
    /* FFmpeg's native vp9 decoder (the comparison side) vs libvpx -
     * two independent implementations of a fully specified format. */
    compare_frames(decode_with("vpx-vp9", "vp9", testvec::vp9_hw_trial,
                               testvec::vp9_hw_trial_len),
                   decode_with("ff-vp9", "vp9", testvec::vp9_hw_trial,
                               testvec::vp9_hw_trial_len));
}

namespace {

ucodec::EncConfig x264_cfg(bool low_latency) {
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

TEST(X264Crossval, LowLatencyBitExact) {
    compare_packets(encode_with("x264", x264_cfg(true), 40),
                    encode_with("ff-x264", x264_cfg(true), 40),
                    "low_latency");
}

TEST(X264Crossval, RecordingBitExact) {
    compare_packets(encode_with("x264", x264_cfg(false), 40),
                    encode_with("ff-x264", x264_cfg(false), 40),
                    "recording");
}

TEST(X265Crossval, LowLatencyBitExact) {
    compare_packets(encode_with("x265", sw_enc_cfg("hevc", true), 40),
                    encode_with("ff-x265", sw_enc_cfg("hevc", true), 40),
                    "low_latency");
}

TEST(X265Crossval, RecordingBitExact) {
    compare_packets(encode_with("x265", sw_enc_cfg("hevc", false), 40),
                    encode_with("ff-x265", sw_enc_cfg("hevc", false), 40),
                    "recording");
}
