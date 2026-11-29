// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Shared shape of the software encoders' recording profile (P1-7).
 *
 * The recording profile (low_latency=0) keeps B-frames, so the software
 * engines run a lookahead. Upstream defaults assume an offline encode:
 * x264 `medium` runs a 40-frame lookahead and auto threads (cores * 1.5,
 * i.e. 24 frame threads on a 16-core machine). A 4K I420 frame is
 * 12.4 MiB, and every frame thread keeps a pool of full-size frames
 * resident, so that shape plateaued at ~2.96 GB RSS on a 4K desktop -
 * unacceptable for a screen recorder running next to the user's apps.
 *
 * The recording profile therefore holds the lookahead at 10 frames and
 * caps frame threads by a frame-pool budget. The budget is deliberately
 * a heuristic: it keeps the pool in the hundreds-of-MB range instead of
 * gigabytes, while still leaving enough threads to encode 4K/24-30 fps
 * in real time with the recording presets. Callers that need a
 * different shape use ucodec_encoder_set_sw_tuning(). */
#ifndef UCODEC_SRC_SW_SW_PROFILE_H
#define UCODEC_SRC_SW_SW_PROFILE_H

#include <algorithm>

namespace ucodec {
namespace sw {

/* Recording lookahead: enough for B-frame decisions, ~1/4 of x264's 40. */
constexpr int kRecordingLookahead = 10;

/* Frame-pool budget for the recording profile. Calibrated at 4K: 400 MiB
 * lands on 4 frame threads (~0.79 GB RSS measured with veryfast/lookahead
 * 10), where the auto 24-thread shape plateaued at 2.96 GB. */
constexpr double kRecordingFramePoolBudget = 400.0 * 1024 * 1024;
/* Resident full-size frames a frame thread keeps (measured shape: the
 * x264 pool grows by ~6-8 frames per frame thread at 4K). */
constexpr double kResidentFramesPerThread = 8.0;
/* Hard ceiling: recording does not need more threads than this to stay
 * real time, and unbounded auto threading is what blew the pool up. */
constexpr int kRecordingMaxThreads = 8;

/* Frame threads for a recording session. autoThreads is the engine's
 * own automatic value (0 when the engine has none); the budget result
 * never exceeds it, and at least two threads stay available so a 4K
 * session keeps encoding while one thread is blocked. */
inline int recording_frame_threads(int width, int height, int autoThreads = 0)
{
    const double frameBytes = 1.5 * width * height;
    int threads = static_cast<int>(kRecordingFramePoolBudget
                                   / (frameBytes * kResidentFramesPerThread));
    threads = std::clamp(threads, 2, kRecordingMaxThreads);
    if (autoThreads > 0)
        threads = std::min(threads, autoThreads);
    return threads;
}

/* ---- Per-session thread budgets (ucodec_encoder_set_sw_tuning /
 * ucodec_decoder_set_threads) --------------------------------------
 *
 * A budget is an upper bound. Engines that cannot use the requested
 * count apply their own ceiling instead of refusing, so a caller can
 * pass one process-wide number to every engine. */

/* x264's internal X264_THREAD_MAX (not in the public header): x264
 * clips a larger i_threads silently at open. */
constexpr int kX264MaxFrameThreads = 128;
/* X265_MAX_FRAME_THREADS: unlike x264, x265's encoder_open() FAILS for
 * a larger frameNumThreads (measured 2026-11-27: 16 opens, 17 and 64
 * return NULL), so the cap must be applied here. */
constexpr int kX265MaxFrameThreads = 16;

/* SVT-AV1 recording sessions never give the encoder more than this many
 * logical processors. SVT's memory steps up with every group of four
 * while its throughput does not follow: 1080p preset 6 (the default
 * when this was measured), moving content, interleaved A/B on a 16-core
 * desktop - 16 logical processors 12.9 fps / 2.54 GB peak, 4 logical
 * processors 12.3 fps / 1.44 GB (4K: 1.5 fps / 6.4 GB vs 2.0 fps /
 * 3.6 GB). Low-latency sessions are unaffected: they hold at most a few
 * hundred MB and keep SVT's automatic choice. */
constexpr int kSvtRecordingMaxLogicalProcessors = 4;

/* The preset vocabularies of the engines whose preset is a number:
 * SVT-AV1 enc_mode (0 = slowest .. 13 = fastest) and libvpx VP9
 * VP8E_SET_CPUUSED (0 = slowest .. 8 = fastest). */
constexpr int kSvtMaxEncMode = 13;
constexpr int kVpxMaxCpuUsed = 8;

/* ---- Rate control (P1-8) ------------------------------------------
 *
 * Low-latency sessions are constant bitrate: a VBV (decoder) buffer of
 * one second keeps the short-term rate near the target, which is what a
 * real-time transport needs. x264 and x265 have no CBR mode in their
 * public API - their CBR shape is ABR with a VBV whose peak rate
 * equals the target - libvpx and SVT-AV1 have native CBR.
 *
 * Recording sessions keep the quality-oriented VBR/ABR shape; a
 * ucodec_sw_tuning vbv_ms request adds (or resizes) the buffer there
 * without pinning the bitrate. */
constexpr int kLowLatencyVbvMs = 1000;

/* Public range of ucodec_sw_tuning.vbv_ms. The upper bound keeps the
 * kbit conversion inside the engines' int fields at the maximum
 * accepted bitrate (2147483647 bps * 10 s = 2.1e7 kbit). */
constexpr int kMaxVbvMs = 10000;

/* VBV buffer size in kbit for an engine whose field is kbit/s and kbit
 * (x264 i_vbv_buffer_size, x265 rc.vbvBufferSize). Never zero: both
 * libraries require a positive buffer once VBV is enabled. */
inline int vbv_kbits(int64_t bitrate, int vbv_ms) {
    const int64_t kbps = bitrate / 1000 > 0 ? bitrate / 1000 : 1;
    const int64_t kbits = kbps * vbv_ms / 1000;
    return kbits > 0 ? static_cast<int>(kbits) : 1;
}

/* Strict decimal parser for the numeric preset vocabularies above:
 * digits only, no sign, no trailing characters. */
inline bool parse_decimal(const std::string& text, int* out) {
    if (text.empty() || text.size() > 3) return false;
    int value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + (c - '0');
    }
    *out = value;
    return true;
}

} // namespace sw
} // namespace ucodec

#endif // UCODEC_SRC_SW_SW_PROFILE_H
