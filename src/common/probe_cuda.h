// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* NVENC/NVDEC discovery trials (internal). Mirror of probe.h's VAAPI
 * trials for the CUDA path; fills has_nvenc/has_nvdec in the public
 * probe result.
 *
 * The translation unit is always compiled, but without
 * UCODEC_ENABLE_NVENC it short-circuits to zeros (reason records
 * "nvenc-not-built"), so callers need no #ifdef and the fallback chain
 * stays uniform across builds.
 *
 * Trial semantics (documented in docs/API.md):
 *   has_nvenc = one 256x256 sysmem NV12 frame encoded through
 *               h264_nvenc. HEVC session capability is verified at
 *               session creation (avcodec_open2 of hevc_nvenc) because
 *               the public probe struct has a single NVENC bit.
 *   has_nvdec = embedded h264 Annex-B stream decoded through
 *               h264_cuvid (sysmem NV12 output).
 * 256x256 because NVENC rejects HEVC sizes below its minimum
 * (~145x49) while VAAPI accepts 64x64; keep one size that works for
 * both, current and future trials. */
#ifndef UCODEC_SRC_COMMON_PROBE_CUDA_H
#define UCODEC_SRC_COMMON_PROBE_CUDA_H

#include "ucodec/ucodec.h"

#include <string>

namespace ucodec {

void run_cuda_trials(ucodec_probe_result* pub, std::string* reason);

} // namespace ucodec

#endif
