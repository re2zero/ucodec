// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2013 Ronald S. Bultje
// SPDX-FileCopyrightText: 2013 Clément Bœsch
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VP9 uncompressed frame header + framing (E5c host layer,
 * docs/DESIGN-ENGINES.md section 5.12). A faithful port of the FFmpeg
 * n6.1 shapes (vp9.c decode_frame_header + read_colorspace_details,
 * the segmentation quantizer/loopfilter derivation of lines 724-771,
 * and the vp9_superframe_split_bsf) for the parts the VA-API host
 * consumes. VP9 is a no-parameter-set family: every frame carries its
 * full syntax inline, so the header state persists across frames
 * exactly like the FFmpeg VP9Context->s.h field (loopfilter deltas and
 * segmentation features carry until the next keyframe/error-resilient/
 * intra-only reset).
 *
 * The compressed header (partition 0, boolean-coded) is NOT parsed
 * here: the VA-API contract has the driver parse it (VADecPicture
 * ParameterBufferVP9 only conveys first_partition_size; the iHD DDI
 * runs its own libvpx-derived header code). The host therefore needs
 * no range decoder for the decode path at all - only the framing
 * arithmetic (frame length = uncompressed header + partition 0 + the
 * 4-byte tile size fields + the last tile), which mirrors FFmpeg
 * decode_tiles / libvpx get_tile_buffer. */
#ifndef UCODEC_SRC_PARSE_VP9_FRAME_H
#define UCODEC_SRC_PARSE_VP9_FRAME_H

#include <cstdint>
#include <vector>

#include "bitreader.h"

namespace ucodec {
namespace parse {

/* FFmpeg FilterMode enum (vp9.h) - the header syntax values. */
enum Vp9FilterMode {
    VP9_FILTER_8TAP_SMOOTH = 0,
    VP9_FILTER_8TAP_REGULAR = 1,
    VP9_FILTER_8TAP_SHARP = 2,
    VP9_FILTER_BILINEAR = 3,
    VP9_FILTER_SWITCHABLE = 4,
};

/* One segmentation feature row (FFmpeg VP9BitstreamHeader->segmentation.
 * feat[i] host-relevant fields; qmul/lflvl are derived, not parsed). */
struct Vp9SegFeat {
    bool q_enabled = false;
    bool lf_enabled = false;
    bool ref_enabled = false;
    bool skip_enabled = false;
    int ref_val = 0;      /* 2 bits: 0 reserved, 1 LAST, 2 GOLDEN, 3 ALT */
    int16_t q_val = 0;    /* signed 8-bit delta (or absolute value) */
    int8_t lf_val = 0;    /* signed 6-bit delta (or absolute value) */
    int16_t qmul[2][2] = {}; /* [y/uv][dc/ac], ff_vp9_{dc,ac}_qlookup */
    uint8_t lflvl[4][2] = {}; /* [ref][mode], VA seg_param.filter_level */
};

/* FFmpeg VP9BitstreamHeader mirror - the persistent per-session header
 * state. The adapter owns one instance across frames. */
struct Vp9HeaderState {
    int profile = 0;
    int bpp = 8;
    bool keyframe = false;
    bool invisible = false;
    bool errorres = false;
    bool intraonly = false;
    int resetctx = 0;
    uint8_t refreshrefmask = 0;
    bool highprecisionmvs = false;
    /* FFmpeg zero-init: FILTER_8TAP_SMOOTH - keyframes never read the
     * filter field, so this default rides the first frames and the
     * driver consumes it through pic_fields.mcomp_filter_type (a
     * SWITCHABLE default here leaves iHD's VP9 pipe reporting the
     * decode INCOMPLETE forever: vaSyncSurface answers HW_BUSY while
     * the surface is actually fine - caught by the pic-param shim
     * diff, the one differing byte in 92) */
    int filtermode = VP9_FILTER_8TAP_SMOOTH;
    bool allowcompinter = false;
    bool refreshctx = false;
    bool parallelmode = false;
    int framectxid = 0;
    int refidx[3] = {0, 0, 0};
    bool signbias[3] = {false, false, false};

    /* loop filter */
    int filter_level = 0;
    int sharpness = 0;
    struct {
        bool enabled = false;
        bool updated = false;
        int8_t mode[2] = {0, 0};
        int8_t ref[4] = {1, 0, -1, -1}; /* keyframe defaults, FFmpeg */
    } lf_delta;

    /* quantizer */
    int yac_qi = 0;
    int8_t ydc_qdelta = 0;
    int8_t uvdc_qdelta = 0;
    int8_t uvac_qdelta = 0;
    bool lossless = false;

    /* segmentation */
    bool seg_enabled = false;
    bool seg_temporal = false;
    bool seg_absolute_vals = false;
    bool seg_update_map = false;
    bool seg_update_data = false;
    uint8_t seg_prob[7] = {};
    uint8_t seg_pred_prob[3] = {};
    Vp9SegFeat feat[8];

    /* tiling */
    int log2_tile_cols = 0;
    int log2_tile_rows = 0;
    int tile_cols = 1;
    int tile_rows = 1;

    /* framing (this frame) */
    int width = 0;
    int height = 0;
    int uncompressed_header_size = 0;
    int compressed_header_size = 0; /* first_partition_size */

    /* show_existing_frame (early-return shape) */
    bool show_existing = false;
    int show_existing_slot = 0;

    bool intra_pic() const { return keyframe || intraonly; }
};

/* Parse outcome. Invalid = FFmpeg AVERROR_INVALIDDATA shapes (bad
 * marker/sync code, missing reference, overread at fixed checkpoints);
 * the adapter turns it into a packet error for the fallback machine. */
enum class Vp9ParseResult { Ok, Invalid };

/* Slot view the parser reads reference geometry from (slot-indexed:
 * refidx arrives mid-parse; FFmpeg checks the availability of all
 * three right after the refidx reads, before the found_ref chain). */
struct Vp9RefView {
    const int (*dims)[2] = nullptr; /* [8][2] {w,h} per slot */
    const bool* valid = nullptr;    /* [8] */
};

/* Decode one frame's uncompressed header (FFmpeg decode_frame_header,
 * minus the SW-only pieces: mvscale, probability contexts). `st`
 * carries state across frames. Outputs width/height on the state. */
Vp9ParseResult parse_uncompressed_header(Vp9HeaderState* st,
                                         BitReader* rb,
                                         const Vp9RefView& refs);

/* Per-segment quantizer multipliers and loopfilter levels (FFmpeg
 * vp9.c lines 724-771): fills feat[i].qmul/lflvl from the parsed
 * quantizer + loopfilter syntax. 8-bit streams only (the direct
 * contract; the caller gates bpp before calling). */
void derive_vp9_seg_params(Vp9HeaderState* st);

/* One frame carved out of a packet. */
struct Vp9Subframe {
    int offset = 0;
    int size = 0;
};

/* Packet framing (the vp9_superframe_split_bsf shape): a superframe
 * packet (index bytes 0xc0-0xdf at the tail) splits into its exact
 * subframes; anything else is ONE frame spanning the whole buffer -
 * VP9 frames are not self-delimiting in-band (the last tile's size is
 * never signaled, it runs to the buffer end), which is exactly why
 * the superframe index and the container framing exist. The historical
 * wrapper decoded one frame per packet the same way; trailing bytes of a raw
 * concatenation are simply never consumed by the tile decoder.
 * Returns the number of frames (always >= 1 for non-empty input,
 * 0 only for the malformed-index case the bsf rejects with EINVAL). */
int split_vp9_frames(const uint8_t* data, int size,
                     std::vector<Vp9Subframe>* out);



} // namespace parse
} // namespace ucodec

#endif
