// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Embedded known-good bitstreams: used for probe trial-decode (a valid
 * stream is needed at runtime) and shared with unit tests. Committed
 * assets: 5 frames, 64x64@25, generated once with x264 baseline
 * (bframes=0:keyint=5) and x265 (bframes=0:keyint=5) from a synthetic
 * testsrc2-style gradient. Regenerate only when the probe contract
 * changes.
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
/* VP9/AV1 probe-trial streams (256x256, clears the 128x128 NVDEC minimum).
 * VP9 "elementary" form = raw frame sequence (no start codes); AV1 = the
 * low-overhead OBU form. See test_vectors.cpp for the generation story. */
extern const unsigned char vp9_hw_trial[];
extern const unsigned int vp9_hw_trial_len;
extern const unsigned char av1_hw_trial[];
extern const unsigned int av1_hw_trial_len;
/* AV1 High profile (4:4:4) keyframe, 64x64: the out-of-face shape for
 * the direct decode contract (dav1d delivers I420 only). TD-31 gate. */
extern const unsigned char av1_444_trial[];
extern const unsigned int av1_444_trial_len;
/* VP8 keyframe, 16x16 (libvpx testsrc). VP8 has no hardware trial slot,
 * so this is test-only: the decoder's known-stream gate. */
extern const unsigned char vp8_keyframe[];
extern const unsigned int vp8_keyframe_len;

} // namespace testvec
} // namespace ucodec

#endif
