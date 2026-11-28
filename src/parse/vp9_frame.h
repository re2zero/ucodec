// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VP9 uncompressed frame header and packet framing (E5c host layer,
 * docs/DESIGN-ENGINES.md section 5.12).
 *
 * VP9 is a no-parameter-set family: every frame carries its full
 * syntax inline, so the header state persists across frames (loop
 * filter deltas and segmentation features stay in force until the next
 * keyframe, intra-only frame or error-resilient frame resets them).
 *
 * The implementation follows the VP9 Bitstream & Decoding Process
 * Specification v0.6 (2016-03-31):
 *   6.2.1  frame sync code
 *   6.2.2  color config
 *   6.2.3  frame size
 *   6.2.4  render size
 *   6.2.5  frame size with references
 *   6.2.7  interpolation filter
 *   6.2.8  loop filter params
 *   6.2.9  quantization params
 *   6.2.11 segmentation params
 *   6.2.13 tile info
 *   6.2.14 tile size calculation
 *   8.6    dequantization tables (src/parse/vp9_quant_tables.h)
 *   Annex B superframe index (packet splitting)
 *
 * The compressed header (partition 0, boolean-coded) is not parsed
 * here: the VA-API contract leaves it to the driver (the picture
 * parameter buffer only conveys first_partition_size; the iHD DDI runs
 * its own header decoder). The host therefore needs no range decoder
 * for the decode path - only the framing arithmetic. */
#ifndef UCODEC_SRC_PARSE_VP9_FRAME_H
#define UCODEC_SRC_PARSE_VP9_FRAME_H

#include <cstdint>
#include <vector>

#include "bitreader.h"

namespace ucodec {
namespace parse {

/* Interpolation filter values (spec 6.2.7: literal_to_type, plus the
 * switchable sentinel). */
enum Vp9FilterMode {
    VP9_FILTER_8TAP_SMOOTH = 0,
    VP9_FILTER_8TAP_REGULAR = 1,
    VP9_FILTER_8TAP_SHARP = 2,
    VP9_FILTER_BILINEAR = 3,
    VP9_FILTER_SWITCHABLE = 4,
};

/* One segmentation feature row. Only the host-relevant fields are
 * kept; qmul/lflvl are derived in derive_vp9_seg_params(). */
struct Vp9SegFeat {
    bool q_enabled = false;
    bool lf_enabled = false;
    bool ref_enabled = false;
    bool skip_enabled = false;
    int ref_val = 0;      /* 2 bits: 0 reserved, 1 LAST, 2 GOLDEN, 3 ALT */
    int16_t q_val = 0;    /* signed 8-bit delta (or absolute value) */
    int8_t lf_val = 0;    /* signed 6-bit delta (or absolute value) */
    int16_t qmul[2][2] = {}; /* [Y/UV][DC/AC] dequantizer scale */
    uint8_t lflvl[4][2] = {}; /* [reference][mode] loop filter level */
};

/* Persistent per-session header state. The adapter owns one instance
 * across frames; every field a later frame may inherit lives here. */
struct Vp9HeaderState {
    int profile = 0;
    int bpp = 8;
    bool keyframe = false;
    bool invisible = false;   /* show_frame == 0 */
    bool errorres = false;    /* error_resilient_mode */
    bool intraonly = false;   /* intra_only */
    int resetctx = 0;         /* reset_frame_context (2 bits) */
    uint8_t refreshrefmask = 0; /* refresh_frame_flags */
    bool highprecisionmvs = false;
    /* The first frame's filter default: keyframes do not read the
     * field, and the driver consumes the inherited value through
     * pic_fields.mcomp_filter_type. A switchable default here makes
     * iHD report the VP9 decode as incomplete forever, so the smooth
     * filter is the safe initial state. */
    int filtermode = VP9_FILTER_8TAP_SMOOTH;
    bool allowcompinter = false;
    bool refreshctx = false;  /* refresh_frame_context */
    bool parallelmode = false; /* frame_parallel_decoding_mode */
    int framectxid = 0;       /* frame_context_idx */
    int refidx[3] = {0, 0, 0};
    bool signbias[3] = {false, false, false};

    /* loop filter */
    int filter_level = 0;
    int sharpness = 0;
    struct {
        bool enabled = false;
        bool updated = false;
        int8_t mode[2] = {0, 0};
        int8_t ref[4] = {1, 0, -1, -1}; /* setup_past_independence */
    } lf_delta;

    /* quantizer */
    int yac_qi = 0;      /* base_q_idx */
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

    /* show_existing_frame early return */
    bool show_existing = false;
    int show_existing_slot = 0; /* frame_to_show_map_idx */

    bool intra_pic() const { return keyframe || intraonly; }
};

/* Parse outcome. Invalid = the syntax is malformed or a referenced
 * slot is not alive; the adapter turns it into a packet error for the
 * fallback machine. */
enum class Vp9ParseResult { Ok, Invalid };

/* Slot view the parser reads reference geometry from. */
struct Vp9RefView {
    const int (*dims)[2] = nullptr; /* [8][2] {w,h} per slot */
    const bool* valid = nullptr;    /* [8] */
};

/* Parse one frame's uncompressed header (spec 6.2). `st` carries state
 * across frames; width/height land on the state. */
Vp9ParseResult parse_uncompressed_header(Vp9HeaderState* st,
                                         BitReader* rb,
                                         const Vp9RefView& refs);

/* Derive the per-segment dequantizer scales (spec 8.6) and loop filter
 * levels (spec 7.2.8) from the parsed syntax. 8-bit streams only; the
 * caller gates bpp before calling. */
void derive_vp9_seg_params(Vp9HeaderState* st);

/* One frame carved out of a packet. */
struct Vp9Subframe {
    int offset = 0;
    int size = 0;
};

/* Split a packet into its coded frames. A superframe (Annex B index at
 * the tail) splits according to the index; anything else is one frame
 * spanning the whole buffer (VP9 frames are not self-delimiting
 * in-band: the last tile's size is never signalled). Returns the frame
 * count (>= 1 for non-empty input, 0 for a malformed index or empty
 * input). */
int split_vp9_frames(const uint8_t* data, int size,
                     std::vector<Vp9Subframe>* out);

} // namespace parse
} // namespace ucodec

#endif
