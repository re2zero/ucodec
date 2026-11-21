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
