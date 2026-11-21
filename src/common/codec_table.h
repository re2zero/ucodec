// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Per-codec descriptor table: one row per codec the library understands.
 * Everything the path implementations and the probe need to know about a
 * codec lives here as data - adding a codec means adding a row (plus its
 * trial stream), not editing six dispatch sites. The canonical name is
 * the accepted ucodec_*_config.codec value and the probe matrix entry
 * name; aliases are accepted spellings at the config boundary only. */
#ifndef UCODEC_SRC_COMMON_CODEC_TABLE_H
#define UCODEC_SRC_COMMON_CODEC_TABLE_H

#include "ffmpeg_util.h"
#include "ucodec/ucodec.h"

#include <string>

namespace ucodec {

struct CodecDesc {
    /* Canonical lowercase name; doubles as codec_caps[].codec. */
    const char* name;
    /* Case-insensitive alternative spellings, nullptr-terminated. */
    const char* const* aliases;
    AVCodecID av_codec_id;

    /* FFmpeg codec names per path (nullptr = path cannot serve this
     * codec; the impl fails honestly with the missing name). */
    const char* sw_encoder;    /* "libx264" */
    const char* vaapi_encoder; /* "h264_vaapi" */
    const char* nvenc_encoder; /* "h264_nvenc" */
    const char* sw_decoder;    /* native decoder name, "h264" */
    const char* nvdec_decoder; /* "h264_cuvid" */

    /* Embedded Annex-B stream + length for probe trial decodes. */
    const unsigned char* trial_stream;
    unsigned trial_stream_len;

    /* ---- per-codec path quirks, kept as data ---- */

    /* UCODEC_FMT_* set (as 1u << fmt) the software encoder takes as RAM
     * input. libx265/libvpx/libsvt only accept yuv420p; libx264 nv12 too. */
    unsigned sw_enc_fmts;
    /* Software encoder options (flat {key, value, ..., nullptr} lists,
     * applied via av_opt_set): low-latency and recording sessions. Option
     * names are per-encoder-family: x264/x265 "preset"+"tune", libvpx
     * "deadline"+"cpu-used", SVT-AV1 "preset". */
    const char* const* sw_ll_opts;
    const char* const* sw_rec_opts;
    /* Trial-encode square size per hw path. VAAPI keeps the historic
     * 64x64 for h264/hevc (validated shape on r600/iHD); vp9/av1 take
     * 256x256 to clear VCU/AV1 encoder minimums. NVENC stays 256x256 for
     * all (HEVC NVENC rejects smaller, S2). */
    int vaapi_trial_size;
    int nvenc_trial_size;
    /* NVENC recording-session B-frames: h264=3 (Pascal-proven, S7), all
     * others 0 (pre-Turing has no HEVC B; VP9/AV1 untested - request only
     * when a generation is proven). VAAPI stays bf=0 for every codec -
     * iHD accepts the open and dies on the first B frame (DESIGN 3.10),
     * so no field for it exists. */
    int nvenc_recording_bf;
    /* VAAPI low-latency rc_mode override, nullptr = encoder default.
     * HEVC asks for CBR since S1. */
    const char* vaapi_ll_rc_mode;
    /* Bitstream filter converting MP4/Matroska per-sample packets
     * (length-prefixed NALs, parameter sets in extradata) into the
     * codec's elementary form, for UCODEC_PKTS_LENGTH_PREFIXED
     * sessions. nullptr = samples already are the elementary form
     * (vp9 raw frames, av1 low-overhead OBU): both modes pass through. */
    const char* mp4_bsf;

    /* E0 engine chains (docs/DESIGN-ENGINES.md): ordered engine-registry
     * ids tried at create, nullptr-terminated, software engine last.
     * The state machines iterate the list; allow_sw_fallback gates
     * entries by engine kind, not chain position - each codec can carry
     * its own chain order (platform rows will list d3d11/mft instead of
     * va/nvenc with zero state-machine changes). Ids name the engine
     * slot; E0 backings are the libavcodec wrappers, swapped in place
     * by the E1/E2/E4/E5 direct-engine batches. */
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
