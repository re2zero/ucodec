// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Embedded known-good bitstreams: used for probe trial-decode (a valid
 * stream is needed at runtime) and shared with unit tests. Generated with:
 *   ffmpeg -f lavfi -i testsrc2=duration=0.2:size=64x64:rate=25 \
 *     -c:v libx264 -profile:v baseline -pix_fmt yuv420p \
 *     -x264-params bframes=0:keyint=5 h264.h264        (5 frames)
 *   ffmpeg ... -c:v libx265 -x265-params bframes=0:keyint=5 hevc.hevc
 */
#ifndef UCODEC_SRC_COMMON_TEST_VECTORS_H
#define UCODEC_SRC_COMMON_TEST_VECTORS_H

#include <cstdint>

namespace ucodec {
namespace testvec {

extern const unsigned char h264_annexb[];
extern const unsigned int h264_annexb_len;   /* 5 frames, 64x64, 25fps */
extern const unsigned char hevc_annexb[];
extern const unsigned int hevc_annexb_len;   /* 5 frames, 64x64, 25fps */
/* HEVC probe-trial stream: 256x256 because NVDEC rejects HEVC below
 * 144x144 (hardware minimum) - see test_vectors.cpp. */
extern const unsigned char hevc_hw_trial_annexb[];
extern const unsigned int hevc_hw_trial_annexb_len; /* 5 frames, 256x256 */

} // namespace testvec
} // namespace ucodec

#endif
