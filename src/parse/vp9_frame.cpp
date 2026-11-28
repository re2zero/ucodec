// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VP9 uncompressed header parsing and packet framing (E5c).
 * See vp9_frame.h for the specification clause map. */
#include "vp9_frame.h"

#include "vp9_quant_tables.h"

namespace ucodec {
namespace parse {

namespace {

/* Spec 4.9.2 s(n): n value bits followed by a sign bit. */
int read_signed(BitReader* rb, int n) {
    const int magnitude = static_cast<int>(rb->u(n));
    return rb->u1() ? -magnitude : magnitude;
}

/* Spec 6.2.13: tile_rows_log2 is a one-or-two bit code (0, 10, 11). */
int read_tile_rows_log2(BitReader* rb) {
    if (!rb->u1()) return 0;
    return 1 + static_cast<int>(rb->u1());
}

/* Spec 6.2.2 color_config. Returns false for the reserved shapes the
 * direct contract refuses (RGB on an even profile, 4:2:0 on profile
 * 1/3, reserved bit set). */
bool read_color_config(Vp9HeaderState* st, BitReader* rb) {
    if (st->profile >= 2) {
        const bool ten_or_twelve = rb->u1() != 0;
        st->bpp = ten_or_twelve ? 12 : 10;
    } else {
        st->bpp = 8;
    }
    const int color_space = static_cast<int>(rb->u(3));
    if (color_space == 7) { /* CS_RGB */
        if (!(st->profile & 1)) return false;
        return rb->u1() == 0; /* reserved_zero */
    }
    rb->u1(); /* color_range */
    if (st->profile & 1) {
        const int subsampling_x = static_cast<int>(rb->u1());
        const int subsampling_y = static_cast<int>(rb->u1());
        if (subsampling_x && subsampling_y) return false;
        if (rb->u1()) return false; /* reserved_zero */
    }
    return true;
}

/* Spec 6.2.14 calc_min_log2_tile_cols with MAX_TILE_WIDTH_B64 = 64. */
int min_log2_tile_cols(int sb64_cols) {
    int log2 = 0;
    while ((64 << log2) < sb64_cols) ++log2;
    return log2;
}

/* Spec 6.2.14 calc_max_log2_tile_cols with MIN_TILE_WIDTH_B64 = 4. */
int max_log2_tile_cols(int sb64_cols) {
    int log2 = 1;
    while ((sb64_cols >> log2) >= 4) ++log2;
    return log2 - 1;
}

/* setup_past_independence: the inherited loop filter deltas and
 * segmentation feature values return to their defaults. */
void reset_independent_state(Vp9HeaderState* st) {
    st->lf_delta.ref[0] = 1;
    st->lf_delta.ref[1] = 0;
    st->lf_delta.ref[2] = -1;
    st->lf_delta.ref[3] = -1;
    st->lf_delta.mode[0] = 0;
    st->lf_delta.mode[1] = 0;
    for (Vp9SegFeat& feat : st->feat) {
        feat.q_enabled = false;
        feat.lf_enabled = false;
        feat.ref_enabled = false;
        feat.skip_enabled = false;
        feat.ref_val = 0;
        feat.q_val = 0;
        feat.lf_val = 0;
    }
}

/* Spec 6.2.8 loop filter params. */
void read_loop_filter_params(Vp9HeaderState* st, BitReader* rb) {
    st->filter_level = static_cast<int>(rb->u(6));
    st->sharpness = static_cast<int>(rb->u(3));
    st->lf_delta.enabled = rb->u1() != 0;
    if (!st->lf_delta.enabled) return;
    st->lf_delta.updated = rb->u1() != 0;
    if (!st->lf_delta.updated) return;
    for (int i = 0; i < 4; ++i) {
        if (rb->u1())
            st->lf_delta.ref[i] = static_cast<int8_t>(read_signed(rb, 6));
    }
    for (int i = 0; i < 2; ++i) {
        if (rb->u1())
            st->lf_delta.mode[i] = static_cast<int8_t>(read_signed(rb, 6));
    }
}

/* Spec 6.2.9 quantization params (the three s(4) fields). */
void read_quant_params(Vp9HeaderState* st, BitReader* rb) {
    st->yac_qi = static_cast<int>(rb->u(8));
    st->ydc_qdelta =
        rb->u1() ? static_cast<int8_t>(read_signed(rb, 4)) : 0;
    st->uvdc_qdelta =
        rb->u1() ? static_cast<int8_t>(read_signed(rb, 4)) : 0;
    st->uvac_qdelta =
        rb->u1() ? static_cast<int8_t>(read_signed(rb, 4)) : 0;
    st->lossless = st->yac_qi == 0 && st->ydc_qdelta == 0 &&
                   st->uvdc_qdelta == 0 && st->uvac_qdelta == 0;
}

/* Spec 6.2.11 segmentation params. */
void read_segmentation_params(Vp9HeaderState* st, BitReader* rb) {
    st->seg_enabled = rb->u1() != 0;
    st->seg_update_map = false;
    st->seg_update_data = false;
    st->seg_temporal = false;
    if (!st->seg_enabled) return;

    if ((st->seg_update_map = rb->u1() != 0)) {
        for (int i = 0; i < 7; ++i)
            st->seg_prob[i] =
                rb->u1() ? static_cast<uint8_t>(rb->u(8)) : 255;
        st->seg_temporal = rb->u1() != 0;
        for (int i = 0; i < 3; ++i) {
            if (st->seg_temporal)
                st->seg_pred_prob[i] =
                    rb->u1() ? static_cast<uint8_t>(rb->u(8)) : 255;
            else
                st->seg_pred_prob[i] = 255;
        }
    }
    if (!(st->seg_update_data = rb->u1() != 0)) return;

    st->seg_absolute_vals = rb->u1() != 0;
    /* Feature order and widths (spec 6.2.11):
     *   SEG_LVL_ALT_Q  - 8 signed bits
     *   SEG_LVL_ALT_LF - 6 signed bits
     *   SEG_LVL_REF_FRAME - 2 unsigned bits
     *   SEG_LVL_SKIP   - no value bits */
    for (int i = 0; i < 8; ++i) {
        Vp9SegFeat& feat = st->feat[i];
        feat.q_enabled = rb->u1() != 0;
        if (feat.q_enabled)
            feat.q_val = static_cast<int16_t>(read_signed(rb, 8));
        feat.lf_enabled = rb->u1() != 0;
        if (feat.lf_enabled)
            feat.lf_val = static_cast<int8_t>(read_signed(rb, 6));
        feat.ref_enabled = rb->u1() != 0;
        if (feat.ref_enabled) feat.ref_val = static_cast<int>(rb->u(2));
        feat.skip_enabled = rb->u1() != 0;
    }
}

/* Spec 6.2.13 tile info. */
void read_tile_info(Vp9HeaderState* st, BitReader* rb, int width) {
    const int sb64_cols = (width + 63) >> 6;
    const int min_log2 = min_log2_tile_cols(sb64_cols);
    const int max_log2 = max_log2_tile_cols(sb64_cols);
    int log2_cols = min_log2;
    while (log2_cols < max_log2) {
        if (!rb->u1()) break;
        ++log2_cols;
    }
    st->log2_tile_cols = log2_cols;
    st->tile_cols = 1 << log2_cols;
    st->log2_tile_rows = read_tile_rows_log2(rb);
    st->tile_rows = 1 << st->log2_tile_rows;
}

/* Spec 6.2.4 render size: two 16-bit fields, not consumed by the host
 * (VA derives the display size from the crop/output window). */
void skip_render_size(BitReader* rb) {
    if (rb->u1()) rb->u(32);
}

} // namespace

Vp9ParseResult parse_uncompressed_header(Vp9HeaderState* st, BitReader* rb,
                                         const Vp9RefView& refs) {
    if (rb->u(2) != 0x2) return Vp9ParseResult::Invalid; /* frame marker */

    /* Spec 6.2: profile_low_bit first, then profile_high_bit. Profile 3
     * carries one reserved bit. */
    st->profile = static_cast<int>(rb->u1());
    st->profile |= static_cast<int>(rb->u1()) << 1;
    if (st->profile == 3) st->profile += static_cast<int>(rb->u1());
    if (st->profile > 3) return Vp9ParseResult::Invalid;

    /* Spec 6.2.3: show_existing_frame returns after the slot index. */
    if (rb->u1()) {
        st->show_existing = true;
        st->show_existing_slot = static_cast<int>(rb->u(3));
        st->uncompressed_header_size = (rb->bit_pos() + 7) / 8;
        return rb->overread() ? Vp9ParseResult::Invalid
                              : Vp9ParseResult::Ok;
    }
    st->show_existing = false;

    /* Spec 6.2.4: frame_type, show_frame, error_resilient_mode. */
    st->keyframe = rb->u1() == 0;
    st->invisible = rb->u1() == 0;
    st->errorres = rb->u1() != 0;

    int width = 0;
    int height = 0;
    if (st->keyframe) {
        /* Spec 6.2.1 frame sync code: 0x49 0x83 0x42. */
        if (rb->u(24) != 0x498342) return Vp9ParseResult::Invalid;
        if (!read_color_config(st, rb)) return Vp9ParseResult::Invalid;
        st->refreshrefmask = 0xff;
        width = static_cast<int>(rb->u(16)) + 1;
        height = static_cast<int>(rb->u(16)) + 1;
        skip_render_size(rb);
    } else {
        st->intraonly = st->invisible ? rb->u1() != 0 : false;
        st->resetctx = st->errorres ? 0 : static_cast<int>(rb->u(2));
        if (st->intraonly) {
            if (rb->u(24) != 0x498342) return Vp9ParseResult::Invalid;
            if (st->profile >= 1) {
                if (!read_color_config(st, rb)) return Vp9ParseResult::Invalid;
            } else {
                st->bpp = 8;
            }
            st->refreshrefmask = static_cast<uint8_t>(rb->u(8));
            width = static_cast<int>(rb->u(16)) + 1;
            height = static_cast<int>(rb->u(16)) + 1;
            skip_render_size(rb);
        } else {
            st->refreshrefmask = static_cast<uint8_t>(rb->u(8));
            for (int i = 0; i < 3; ++i) {
                st->refidx[i] = static_cast<int>(rb->u(3));
                st->signbias[i] = rb->u1() != 0 && !st->errorres;
            }
            /* Spec 7.2.6: all three referenced slots must be alive. */
            for (int i = 0; i < 3; ++i) {
                if (!refs.valid[st->refidx[i]])
                    return Vp9ParseResult::Invalid;
            }
            /* Spec 6.2.5 frame_size_with_refs: the first reference
             * whose size is adopted wins; otherwise the size is coded
             * inline. */
            if (rb->u1()) {
                width = refs.dims[st->refidx[0]][0];
                height = refs.dims[st->refidx[0]][1];
            } else if (rb->u1()) {
                width = refs.dims[st->refidx[1]][0];
                height = refs.dims[st->refidx[1]][1];
            } else if (rb->u1()) {
                width = refs.dims[st->refidx[2]][0];
                height = refs.dims[st->refidx[2]][1];
            } else {
                width = static_cast<int>(rb->u(16)) + 1;
                height = static_cast<int>(rb->u(16)) + 1;
            }
            skip_render_size(rb);
            st->highprecisionmvs = rb->u1() != 0;
            /* Spec 6.2.7 interpolation filter. */
            st->filtermode =
                rb->u1() ? static_cast<int>(VP9_FILTER_SWITCHABLE)
                         : static_cast<int>(rb->u(2));
        }
    }

    /* allow_comp_inter is derived, not coded (spec 7.2.4). */
    st->allowcompinter = st->signbias[0] != st->signbias[1] ||
                         st->signbias[0] != st->signbias[2];

    /* Spec 6.2.4 tail. Error-resilient frames force the defaults. */
    st->refreshctx = st->errorres ? false : rb->u1() != 0;
    st->parallelmode = st->errorres ? true : rb->u1() != 0;
    st->framectxid = static_cast<int>(rb->u(2));
    if (st->intra_pic()) st->framectxid = 0;

    /* setup_past_independence runs for intra and error-resilient
     * frames; the inherited filter/segmentation values are reset
     * before the new frame's syntax is read. */
    if (st->intra_pic() || st->errorres) reset_independent_state(st);

    read_loop_filter_params(st, rb);
    read_quant_params(st, rb);
    read_segmentation_params(st, rb);
    if (width <= 0 || height <= 0) return Vp9ParseResult::Invalid;
    st->width = width;
    st->height = height;
    read_tile_info(st, rb, width);

    st->compressed_header_size = static_cast<int>(rb->u(16));
    st->uncompressed_header_size = (rb->bit_pos() + 7) / 8;
    if (rb->overread()) return Vp9ParseResult::Invalid;
    /* The compressed header must fit in the remaining frame bytes. */
    if (st->compressed_header_size * 8 > rb->bits_left())
        return Vp9ParseResult::Invalid;
    return Vp9ParseResult::Ok;
}

namespace {

/* Clip to the range representable by `bits` bits (spec uses
 * Clip3(0, 255, q) for the quantizer index and the same shape for the
 * filter level's 6-bit domain). */
int clip_to_bits(int value, int bits) {
    const int max = (1 << bits) - 1;
    if (value < 0) return 0;
    return value > max ? max : value;
}

} // namespace

void derive_vp9_seg_params(Vp9HeaderState* st) {
    /* Spec 8.6: row = (BitDepth - 8) >> 1. */
    const int row = st->bpp == 10 ? 1 : (st->bpp == 12 ? 2 : 0);
    const int16_t* dc_q = kVp9DcQ[row];
    const int16_t* ac_q = kVp9AcQ[row];

    const int segment_count = st->seg_enabled ? 8 : 1;
    for (int i = 0; i < segment_count; ++i) {
        Vp9SegFeat& feat = st->feat[i];

        /* Segment quantizer feature: absolute value or delta against
         * base_q_idx, then the per-plane DC/AC deltas. */
        int q_ac_y = st->yac_qi;
        if (st->seg_enabled && feat.q_enabled) {
            q_ac_y = st->seg_absolute_vals
                         ? clip_to_bits(feat.q_val, 8)
                         : clip_to_bits(st->yac_qi + feat.q_val, 8);
        }
        const int q_dc_y = clip_to_bits(q_ac_y + st->ydc_qdelta, 8);
        const int q_dc_uv = clip_to_bits(q_ac_y + st->uvdc_qdelta, 8);
        const int q_ac_uv = clip_to_bits(q_ac_y + st->uvac_qdelta, 8);
        feat.qmul[0][0] = dc_q[q_dc_y];
        feat.qmul[0][1] = ac_q[q_ac_y];
        feat.qmul[1][0] = dc_q[q_dc_uv];
        feat.qmul[1][1] = ac_q[q_ac_uv];

        /* Loop filter level: the segment feature first, then the
         * reference/mode deltas. Deltas are doubled once the base
         * level reaches 32 (spec 7.2.8 semantics). */
        const int delta_shift = st->filter_level >= 32 ? 1 : 0;
        int level = st->filter_level;
        if (st->seg_enabled && feat.lf_enabled) {
            level = st->seg_absolute_vals
                        ? clip_to_bits(feat.lf_val, 6)
                        : clip_to_bits(st->filter_level + feat.lf_val, 6);
        }
        if (st->lf_delta.enabled) {
            const int level_intra =
                clip_to_bits(level + (st->lf_delta.ref[0] << delta_shift), 6);
            feat.lflvl[0][0] = static_cast<uint8_t>(level_intra);
            feat.lflvl[0][1] = static_cast<uint8_t>(level_intra);
            for (int ref = 1; ref < 4; ++ref) {
                feat.lflvl[ref][0] = static_cast<uint8_t>(clip_to_bits(
                    level + ((st->lf_delta.ref[ref] + st->lf_delta.mode[0])
                             << delta_shift),
                    6));
                feat.lflvl[ref][1] = static_cast<uint8_t>(clip_to_bits(
                    level + ((st->lf_delta.ref[ref] + st->lf_delta.mode[1])
                             << delta_shift),
                    6));
            }
        } else {
            for (int ref = 0; ref < 4; ++ref) {
                feat.lflvl[ref][0] = static_cast<uint8_t>(level);
                feat.lflvl[ref][1] = static_cast<uint8_t>(level);
            }
        }
    }
}

int split_vp9_frames(const uint8_t* data, int size,
                     std::vector<Vp9Subframe>* out) {
    out->clear();
    if (!data || size <= 0) return 0;

    /* Annex B.4: a chunk is a superframe when the final byte carries
     * the marker 0b110 in its top bits and the byte at the index head
     * repeats it. The index holds one size per frame. */
    if (size >= 2) {
        const int marker = data[size - 1];
        if ((marker & 0xe0) == 0xc0) {
            const int size_bytes = 1 + ((marker >> 3) & 0x3);
            const int frame_count = 1 + (marker & 0x7);
            const int index_size = 2 + frame_count * size_bytes;
            if (size >= index_size && data[size - index_size] == marker) {
                const int base = size + 1 - index_size;
                long long total = 0;
                int offset = 0;
                for (int i = 0; i < frame_count; ++i) {
                    /* The index is byte-oriented outside the VP9
                     * bitstream proper; encoders store sizes
                     * little-endian (Annex B.2.1 f(SzBytes)). */
                    int frame_size = 0;
                    for (int j = 0; j < size_bytes; ++j)
                        frame_size |= data[base + i * size_bytes + j]
                                      << (j * 8);
                    total += frame_size;
                    if (frame_size <= 0 || total > size - index_size)
                        return 0; /* malformed index */
                    out->push_back(Vp9Subframe{offset, frame_size});
                    offset += frame_size;
                }
                return static_cast<int>(out->size());
            }
        }
    }

    /* Not a superframe: one frame spans the whole chunk. */
    out->push_back(Vp9Subframe{0, size});
    return 1;
}

} // namespace parse
} // namespace ucodec
