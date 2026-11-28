// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Per-codec descriptor table: one row per codec the library understands.
 * Everything the path implementations and the probe need to know about a
 * codec lives here as data - adding a codec means adding a row (plus its
 * trial stream), not editing six dispatch sites. The canonical name is
 * the accepted ucodec_*_config.codec value and the probe matrix entry
 * name; aliases are accepted spellings at the config boundary only. */
#ifndef UCODEC_SRC_COMMON_CODEC_TABLE_H
#define UCODEC_SRC_COMMON_CODEC_TABLE_H

#include "ucodec/ucodec.h"

#include <string>

namespace ucodec {

struct CodecDesc {
    /* Canonical lowercase name; doubles as codec_caps[].codec. */
    const char* name;
    /* Case-insensitive alternative spellings, nullptr-terminated. */
    const char* const* aliases;

    /* Embedded Annex-B stream + length for probe trial decodes. */
    const unsigned char* trial_stream;
    unsigned trial_stream_len;

    /* ---- per-codec path quirks, kept as data ---- */

    /* UCODEC_FMT_* set (as 1u << fmt) the software encoder takes as RAM
     * input. x265/libvpx/SVT-AV1 only accept yuv420p; x264 nv12 too. */
    unsigned sw_enc_fmts;
    /* Software encoder options (flat {key, value, ..., nullptr} lists):
     * low-latency and recording sessions. Option names are per-encoder-
     * family: x264/x265 "preset"+"tune", libvpx "deadline"+"cpu-used",
     * SVT-AV1 "preset". */
    const char* const* sw_ll_opts;
    const char* const* sw_rec_opts;
    /* Trial-encode square size per hw path. VAAPI keeps the historic
     * 64x64 for h264/hevc; NVENC stays 256x256 (HEVC NVENC rejects
     * smaller, S2). */
    int vaapi_trial_size;
    int nvenc_trial_size;
    /* NVENC recording-session B-frames: h264=3 (Pascal-proven, S7), all
     * others 0 (pre-Turing has no HEVC B; VP9/AV1 untested - request only
     * when a generation is proven). VAAPI stays bf=0 for every codec. */
    int nvenc_recording_bf;
    /* MP4/Matroska per-sample packets carry length-prefixed NALs and
     * parameter sets in extradata: UCODEC_PKTS_LENGTH_PREFIXED sessions
     * convert through the direct MP4 -> Annex-B relay. false = samples
     * already are the elementary form (vp9 raw frames, av1 low-overhead
     * OBU): both modes pass through. */
    bool mp4_to_annexb;

    /* E0 engine chains (docs/DESIGN-ENGINES.md): ordered engine-registry
     * ids tried at create, nullptr-terminated, software engine last.
     * The state machines iterate the list; allow_sw_fallback gates
     * entries by engine kind, not chain position - each codec can carry
     * its own chain order. Every listed id is served by a direct engine
     * (src/hw or src/sw); there is no libavcodec fallback. */
    const char* const* enc_engines;
    const char* const* dec_engines;
};

/* All rows, in probe codec_caps order. Size <= UCODEC_MAX_CODECS. */
const CodecDesc* codec_table();
int codec_table_size();

/* Exact canonical-name lookup; nullptr when unknown. */
const CodecDesc* find_codec(const std::string& canonical_name);

/* Lowercase + alias-map a caller codec string to the canonical name,
 * "" when unknown. Moved from format.cpp; now table-driven. */
std::string canonical_codec(const char* codec);

/* '"h264", "hevc"' - config rejection message helper, stays correct as
 * rows are added. */
std::string codec_name_list();

/* Probe matrix lookup by canonical name. ucodec_probe() always fills
 * n_codec_caps == codec_table_size(), so a validated codec always hits;
 * nullptr only for an unknown name. */
const ucodec_codec_caps* find_caps(const ucodec_probe_result& probe,
                                  const std::string& canonical_name);

} // namespace ucodec

#endif
