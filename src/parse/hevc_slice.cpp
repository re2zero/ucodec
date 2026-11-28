// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2012-2013 Guillaume Martres
// SPDX-FileCopyrightText: 2012-2013 Mickael Raulet
// SPDX-FileCopyrightText: 2012-2013 Gildas Cocherel
// SPDX-FileCopyrightText: 2012-2013 Wassim Hamidouche
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "hevc_slice.h"

#include <algorithm>

namespace ucodec {
namespace parse {

namespace {

/* FFmpeg pred_weight_table (hevcdec.c): absolute parsed weights the
 * VA adapter turns into deltas. */
bool parse_pred_weight_table(BitReader* rb, const HevcSps& sps,
                             const HevcPps& pps, HevcSliceHeader* out) {
    const int luma_den_raw = static_cast<int>(rb->ue());
    if (luma_den_raw < 0 || luma_den_raw > 7) return false;
    out->luma_log2_weight_denom =
        std::min(luma_den_raw, 7); /* av_clip_uintp2(x, 3) */
    if (sps.chroma_format_idc != 0) {
        const int64_t chroma_den =
            static_cast<int64_t>(luma_den_raw) + rb->se();
        if (chroma_den < 0 || chroma_den > 7) return false;
        out->chroma_log2_weight_denom = static_cast<int>(chroma_den);
    }
    /* unflagged entries carry their defaults (FFmpeg's else branches;
     * the VA delta form needs weight - (1 << denom) == 0 there) */
    for (int i = 0; i < kHevcMaxRefs; ++i) {
        out->luma_weight_l0[i] = out->luma_weight_l1[i] =
            static_cast<int16_t>(1 << out->luma_log2_weight_denom);
        out->chroma_weight_l0[i][0] = out->chroma_weight_l0[i][1] =
            out->chroma_weight_l1[i][0] = out->chroma_weight_l1[i][1] =
                static_cast<int16_t>(1 << out->chroma_log2_weight_denom);
    }
    for (int i = 0; i < out->nb_refs[0]; ++i) {
        out->luma_weight_l0[i] =
            static_cast<int16_t>(1 << out->luma_log2_weight_denom);
        out->luma_offset_l0[i] = 0;
        out->chroma_weight_l0[i][0] = out->chroma_weight_l0[i][1] =
            static_cast<int16_t>(1 << out->chroma_log2_weight_denom);
        out->chroma_offset_l0[i][0] = out->chroma_offset_l0[i][1] = 0;
    }
    int luma_flag_l0[kHevcMaxRefs] = {}, chroma_flag_l0[kHevcMaxRefs] = {};
    for (int i = 0; i < out->nb_refs[0]; ++i)
        luma_flag_l0[i] = static_cast<int>(rb->u1());
    if (sps.chroma_format_idc != 0) {
        for (int i = 0; i < out->nb_refs[0]; ++i)
            chroma_flag_l0[i] = static_cast<int>(rb->u1());
    }
    for (int i = 0; i < out->nb_refs[0]; ++i) {
        if (luma_flag_l0[i]) {
            const int dw = rb->se();
            if (static_cast<int8_t>(dw) != dw) return false;
            out->luma_weight_l0[i] =
                static_cast<int16_t>((1 << out->luma_log2_weight_denom) + dw);
            const int off = rb->se();
            if (static_cast<int8_t>(off) != off) return false;
            out->luma_offset_l0[i] = static_cast<int16_t>(off);
        }
        if (chroma_flag_l0[i]) {
            for (int j = 0; j < 2; ++j) {
                const int dw = rb->se();
                const int dof = rb->se();
                if (static_cast<int8_t>(dw) != dw || dof < -(1 << 17) ||
                    dof > (1 << 17))
                    return false;
                out->chroma_weight_l0[i][j] =
                    static_cast<int16_t>((1 << out->chroma_log2_weight_denom) +
                                         dw);
                out->chroma_offset_l0[i][j] = static_cast<int16_t>(
                    std::clamp(dof -
                                   ((128 * out->chroma_weight_l0[i][j]) >>
                                    out->chroma_log2_weight_denom) +
                                   128,
                               -128, 127));
            }
        }
    }
    if (out->slice_type != HEVC_SLICE_B) return true;
    int luma_flag_l1[kHevcMaxRefs] = {}, chroma_flag_l1[kHevcMaxRefs] = {};
    for (int i = 0; i < out->nb_refs[1]; ++i)
        luma_flag_l1[i] = static_cast<int>(rb->u1());
    if (sps.chroma_format_idc != 0) {
        for (int i = 0; i < out->nb_refs[1]; ++i)
            chroma_flag_l1[i] = static_cast<int>(rb->u1());
    } else {
        for (int i = 0; i < out->nb_refs[1]; ++i) chroma_flag_l1[i] = 0;
    }
    for (int i = 0; i < out->nb_refs[1]; ++i) {
        if (luma_flag_l1[i]) {
            const int dw = rb->se();
            if (static_cast<int8_t>(dw) != dw) return false;
            out->luma_weight_l1[i] =
                static_cast<int16_t>((1 << out->luma_log2_weight_denom) + dw);
            const int off = rb->se();
            if (static_cast<int8_t>(off) != off) return false;
            out->luma_offset_l1[i] = static_cast<int16_t>(off);
        }
        if (chroma_flag_l1[i]) {
            for (int j = 0; j < 2; ++j) {
                const int dw = rb->se();
                const int dof = rb->se();
                if (static_cast<int8_t>(dw) != dw || dof < -(1 << 17) ||
                    dof > (1 << 17))
                    return false;
                out->chroma_weight_l1[i][j] =
                    static_cast<int16_t>((1 << out->chroma_log2_weight_denom) +
                                         dw);
                out->chroma_offset_l1[i][j] = static_cast<int16_t>(
                    std::clamp(dof -
                                   ((128 * out->chroma_weight_l1[i][j]) >>
                                    out->chroma_log2_weight_denom) +
                                   128,
                               -128, 127));
            }
        }
    }
    (void)pps;
    return !rb->overread();
}

int ceil_log2(unsigned v) {
    int bits = 0;
    while ((1u << bits) < v) ++bits;
    return bits;
}

} // namespace

HevcSliceResult parse_slice_header(BitReader* rb, const HevcPps& pps,
                                   const HevcSps& sps, HevcSliceView* view,
                                   HevcSliceHeader* out) {
    /* rb sits AFTER the 2-byte NAL header (the caller parsed it over
     * the raw bytes) - do not re-read the header here. */
    out->first_slice_in_pic_flag = static_cast<int>(rb->u1());
    /* the duplicate-first-slice skip is the adapter's call (it knows
     * whether a picture is open) */

    const bool irap = hevc_is_irap(view->nal_type);
    const bool is_idr = hevc_is_idr(view->nal_type);

    out->no_output_of_prior_pics_flag = 0;
    if (irap) out->no_output_of_prior_pics_flag = static_cast<int>(rb->u1());
    if (view->nal_type == HEVC_NAL_CRA_NUT && view->last_eos)
        out->no_output_of_prior_pics_flag = 1;

    out->pps_id = static_cast<int>(rb->ue());
    if (out->pps_id >= kHevcMaxPpsCount) return HevcSliceResult::Fail;

    out->dependent_slice_segment_flag = 0;
    if (!out->first_slice_in_pic_flag) {
        if (pps.dependent_slice_segments_enabled_flag)
            out->dependent_slice_segment_flag = static_cast<int>(rb->u1());
        const int addr_bits =
            ceil_log2(static_cast<unsigned>(sps.ctb_width * sps.ctb_height));
        out->slice_segment_addr = static_cast<int>(rb->u(addr_bits));
        if (out->slice_segment_addr >= sps.ctb_width * sps.ctb_height)
            return HevcSliceResult::Fail;
        if (!out->dependent_slice_segment_flag) ++view->slice_idx;
    } else {
        out->slice_segment_addr = 0;
        view->slice_idx = 0;
    }

    if (!out->dependent_slice_segment_flag) {
        for (int i = 0; i < pps.num_extra_slice_header_bits; ++i) rb->u1();

        out->slice_type = static_cast<int>(rb->ue());
        if (out->slice_type != HEVC_SLICE_B &&
            out->slice_type != HEVC_SLICE_P &&
            out->slice_type != HEVC_SLICE_I)
            return HevcSliceResult::Fail;
        /* IRAP inter slices need SCC curr-pic-ref - out of contract */
        if (irap && out->slice_type != HEVC_SLICE_I)
            return HevcSliceResult::Fail;

        out->pic_output_flag = 1;
        if (pps.output_flag_present_flag)
            out->pic_output_flag = static_cast<int>(rb->u1());
        if (sps.separate_colour_plane_flag)
            out->colour_plane_id = static_cast<int>(rb->u(2));

        if (!is_idr) {
            out->pic_order_cnt_lsb =
                static_cast<int>(rb->u(sps.log2_max_poc_lsb));
            int poc = hevc_compute_poc(sps, view->poc_tid0,
                                       out->pic_order_cnt_lsb,
                                       view->nal_type);
            if (!out->first_slice_in_pic_flag && poc != view->poc)
                poc = view->poc; /* FFmpeg warn shape (EXPLODE off) */
            view->poc = poc;

            out->short_term_ref_pic_set_sps_flag =
                static_cast<int>(rb->u1());
            int pos_start = rb->bit_pos();
            if (!out->short_term_ref_pic_set_sps_flag) {
                if (!parse_short_term_rps(rb, &out->slice_rps, sps, 1))
                    return HevcSliceResult::Fail;
                out->short_term_rps_idx = -1;
            } else {
                if (!sps.nb_st_rps) return HevcSliceResult::Fail;
                const int numbits =
                    ceil_log2(static_cast<unsigned>(sps.nb_st_rps));
                const int rps_idx =
                    numbits > 0 ? static_cast<int>(rb->u(numbits)) : 0;
                if (rps_idx >= sps.nb_st_rps) return HevcSliceResult::Fail;
                out->short_term_rps_idx = rps_idx;
            }
            out->short_term_ref_pic_set_size =
                rb->bit_pos() - pos_start;

            pos_start = rb->bit_pos();
            /* FFmpeg tolerates an invalid LT RPS (EXPLODE off) and
             * proceeds with whatever parsed. */
            (void)parse_long_term_rps(rb, sps, view->poc,
                                      out->pic_order_cnt_lsb,
                                      &out->long_term_rps);
            out->long_term_ref_pic_set_size =
                rb->bit_pos() - pos_start;

            out->slice_temporal_mvp_enabled_flag =
                sps.sps_temporal_mvp_enabled_flag
                    ? static_cast<int>(rb->u1())
                    : 0;
        } else {
            view->poc = 0;
            out->pic_order_cnt_lsb = 0;
            out->short_term_ref_pic_set_sps_flag = 0;
            out->short_term_ref_pic_set_size = 0;
            out->short_term_rps_idx = -1;
            out->slice_temporal_mvp_enabled_flag = 0;
        }

        /* spec 8.3.1: POC of a tid-0 non-RASL-family picture seeds the
         * POC MSB state (FFmpeg pocTid0). */
        if (out->first_slice_in_pic_flag && view->temporal_id == 0 &&
            view->nal_type != HEVC_NAL_TRAIL_N &&
            view->nal_type != HEVC_NAL_TSA_N &&
            view->nal_type != HEVC_NAL_STSA_N &&
            view->nal_type != HEVC_NAL_RADL_N &&
            view->nal_type != HEVC_NAL_RADL_R &&
            view->nal_type != HEVC_NAL_RASL_N &&
            view->nal_type != HEVC_NAL_RASL_R)
            view->poc_tid0 = view->poc;

        if (sps.sao_enabled) {
            out->slice_sample_adaptive_offset_flag[0] =
                static_cast<int>(rb->u1());
            if (sps.chroma_format_idc)
                out->slice_sample_adaptive_offset_flag[1] =
                    static_cast<int>(rb->u1());
        } else {
            out->slice_sample_adaptive_offset_flag[0] = 0;
            out->slice_sample_adaptive_offset_flag[1] = 0;
        }

        out->nb_refs[0] = out->nb_refs[1] = 0;
        if (out->slice_type == HEVC_SLICE_P ||
            out->slice_type == HEVC_SLICE_B) {
            out->nb_refs[0] = pps.num_ref_idx_l0_default_active;
            if (out->slice_type == HEVC_SLICE_B)
                out->nb_refs[1] = pps.num_ref_idx_l1_default_active;
            if (rb->u1()) { /* num_ref_idx_active_override_flag */
                out->nb_refs[0] = static_cast<int>(rb->ue()) + 1;
                if (out->slice_type == HEVC_SLICE_B)
                    out->nb_refs[1] = static_cast<int>(rb->ue()) + 1;
            }
            if (out->nb_refs[0] >= kHevcMaxRefs ||
                out->nb_refs[1] >= kHevcMaxRefs)
                return HevcSliceResult::Fail;

            /* total refs in the frame RPS (ff_hevc_frame_nb_refs):
             * used entries of the resolved ST RPS + used LT entries */
            const HevcStRps* st =
                out->short_term_ref_pic_set_sps_flag
                    ? &sps.st_rps[out->short_term_rps_idx]
                    : &out->slice_rps;
            int frame_nb_refs = 0;
            if (st) {
                for (int i = 0; i < st->num_delta_pocs; ++i)
                    frame_nb_refs += st->used[i] ? 1 : 0;
            }
            for (int i = 0; i < out->long_term_rps.nb_refs; ++i)
                frame_nb_refs += out->long_term_rps.used[i] ? 1 : 0;
            if (!frame_nb_refs) return HevcSliceResult::Fail;

            out->rpl_modification_flag[0] = 0;
            out->rpl_modification_flag[1] = 0;
            if (pps.lists_modification_present_flag && frame_nb_refs > 1) {
                out->rpl_modification_flag[0] = static_cast<int>(rb->u1());
                if (out->rpl_modification_flag[0]) {
                    const int bits =
                        ceil_log2(static_cast<unsigned>(frame_nb_refs));
                    for (int i = 0; i < out->nb_refs[0]; ++i)
                        out->list_entry_lx[0][i] =
                            static_cast<int>(rb->u(bits));
                }
                if (out->slice_type == HEVC_SLICE_B) {
                    out->rpl_modification_flag[1] =
                        static_cast<int>(rb->u1());
                    if (out->rpl_modification_flag[1]) {
                        const int bits =
                            ceil_log2(static_cast<unsigned>(frame_nb_refs));
                        for (int i = 0; i < out->nb_refs[1]; ++i)
                            out->list_entry_lx[1][i] =
                                static_cast<int>(rb->u(bits));
                    }
                }
            }

            if (out->slice_type == HEVC_SLICE_B)
                out->mvd_l1_zero_flag = static_cast<int>(rb->u1());
            out->cabac_init_flag =
                pps.cabac_init_present_flag ? static_cast<int>(rb->u1()) : 0;

            out->collocated_ref_idx = 0;
            out->collocated_list = 0; /* L0 */
            if (out->slice_temporal_mvp_enabled_flag) {
                if (out->slice_type == HEVC_SLICE_B)
                    out->collocated_list =
                        !static_cast<int>(rb->u1()); /* 0 => L1 */
                if (out->nb_refs[out->collocated_list] > 1) {
                    out->collocated_ref_idx = static_cast<int>(rb->ue());
                    if (out->collocated_ref_idx >=
                        out->nb_refs[out->collocated_list])
                        return HevcSliceResult::Fail;
                }
            }

            if ((pps.weighted_pred_flag &&
                 out->slice_type == HEVC_SLICE_P) ||
                (pps.weighted_bipred_flag &&
                 out->slice_type == HEVC_SLICE_B)) {
                if (!parse_pred_weight_table(rb, sps, pps, out))
                    return HevcSliceResult::Fail;
            }

            out->max_num_merge_cand = 5 - static_cast<int>(rb->ue());
            if (out->max_num_merge_cand < 1 ||
                out->max_num_merge_cand > 5)
                return HevcSliceResult::Fail;
        }

        out->slice_qp_delta = rb->se();
        if (pps.pic_slice_level_chroma_qp_offsets_present_flag) {
            out->slice_cb_qp_offset = rb->se();
            out->slice_cr_qp_offset = rb->se();
            if (out->slice_cb_qp_offset < -12 ||
                out->slice_cb_qp_offset > 12 ||
                out->slice_cr_qp_offset < -12 ||
                out->slice_cr_qp_offset > 12)
                return HevcSliceResult::Fail;
        } else {
            out->slice_cb_qp_offset = 0;
            out->slice_cr_qp_offset = 0;
        }
        /* SCC act offsets / rext cu-chroma flag: Main profile carries
         * neither (the PPS markers were rejected at parse) */

        if (pps.deblocking_filter_control_present_flag) {
            int override_flag = 0;
            if (pps.deblocking_filter_override_enabled_flag)
                override_flag = static_cast<int>(rb->u1());
            if (override_flag) {
                out->disable_deblocking_filter_flag =
                    static_cast<int>(rb->u1());
                if (!out->disable_deblocking_filter_flag) {
                    const int beta = rb->se();
                    const int tc = rb->se();
                    if (beta < -6 || beta > 6 || tc < -6 || tc > 6)
                        return HevcSliceResult::Fail;
                    out->beta_offset = beta * 2;
                    out->tc_offset = tc * 2;
                }
            } else {
                out->disable_deblocking_filter_flag = pps.disable_dbf;
                out->beta_offset = pps.beta_offset;
                out->tc_offset = pps.tc_offset;
            }
        } else {
            out->disable_deblocking_filter_flag = 0;
            out->beta_offset = 0;
            out->tc_offset = 0;
        }

        if (pps.seq_loop_filter_across_slices_enabled_flag &&
            (out->slice_sample_adaptive_offset_flag[0] ||
             out->slice_sample_adaptive_offset_flag[1] ||
             !out->disable_deblocking_filter_flag)) {
            out->slice_loop_filter_across_slices_enabled_flag =
                static_cast<int>(rb->u1());
        } else {
            out->slice_loop_filter_across_slices_enabled_flag =
                pps.seq_loop_filter_across_slices_enabled_flag;
        }
    }

    out->num_entry_point_offsets = 0;
    if (pps.tiles_enabled_flag || pps.entropy_coding_sync_enabled_flag) {
        const unsigned n = rb->ue();
        if (n > static_cast<unsigned>(rb->bits_left()))
            return HevcSliceResult::Fail;
        out->num_entry_point_offsets = static_cast<int>(n);
        if (n > 0) {
            const int offset_len = static_cast<int>(rb->ue()) + 1;
            if (offset_len < 1 || offset_len > 32)
                return HevcSliceResult::Fail;
            for (unsigned i = 0; i < n; ++i) rb->u(offset_len);
        }
    }
    if (pps.slice_header_extension_present_flag) {
        const unsigned length = rb->ue();
        if (static_cast<int64_t>(length) * 8 > rb->bits_left())
            return HevcSliceResult::Fail;
        for (unsigned i = 0; i < length; ++i) rb->u(8);
    }

    /* inferred parameters (FFmpeg tail) */
    out->slice_qp =
        26 + pps.pic_init_qp_minus26 + out->slice_qp_delta;
    if (out->slice_qp > 51 || out->slice_qp < -sps.qp_bd_offset)
        return HevcSliceResult::Fail;

    if (out->slice_segment_addr == 0 && out->dependent_slice_segment_flag)
        return HevcSliceResult::Fail; /* impossible slice segment */
    if (rb->overread()) return HevcSliceResult::Fail;

    /* VA slice data byte offset: bits consumed over the RBSP counted
     * from the NAL unit header start (the FFmpeg GetBitContext spans
     * the 2-byte NAL header, so its get_bits_count includes those 16
     * bits), +1 for the byte_alignment() bit, rounded up (the
     * vaapi_hevc (get_bits_count + 1 + 7) / 8 shape). rb's own count
     * starts after the header - add the 16 header bits back. */
    out->slice_data_byte_offset = (rb->bit_pos() + 16 + 1 + 7) / 8;
    return HevcSliceResult::Ok;
}

} // namespace parse
} // namespace ucodec
