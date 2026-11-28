// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC slice segment header parsing from ITU-T Rec. H.265.
 * See hevc_slice.h for the clause map. */
#include "hevc_slice.h"

#include <algorithm>

namespace ucodec {
namespace parse {

namespace {

int ceil_log2(unsigned value) {
    int bits = 0;
    while ((1u << bits) < value) ++bits;
    return bits;
}

/* 7.3.6.3 pred_weight_table: the host keeps absolute weights; the VA
 * adapter converts them to the delta form. */
bool parse_pred_weight_table(BitReader* rb, const HevcSps& sps,
                             HevcSliceHeader* out) {
    const int luma_den_raw = static_cast<int>(rb->ue());
    if (luma_den_raw < 0 || luma_den_raw > 7) return false;
    out->luma_log2_weight_denom = luma_den_raw;
    if (sps.chroma_format_idc != 0) {
        const int64_t chroma_den =
            static_cast<int64_t>(luma_den_raw) + rb->se();
        if (chroma_den < 0 || chroma_den > 7) return false;
        out->chroma_log2_weight_denom = static_cast<int>(chroma_den);
    }
    /* Entries whose flag is absent carry the identity weight. */
    const int luma_default = 1 << out->luma_log2_weight_denom;
    const int chroma_default = 1 << out->chroma_log2_weight_denom;
    for (int i = 0; i < kHevcMaxRefs; ++i) {
        out->luma_weight_l0[i] = out->luma_weight_l1[i] =
            static_cast<int16_t>(luma_default);
        out->chroma_weight_l0[i][0] = out->chroma_weight_l0[i][1] =
            out->chroma_weight_l1[i][0] = out->chroma_weight_l1[i][1] =
                static_cast<int16_t>(chroma_default);
    }

    int luma_flag_l0[kHevcMaxRefs] = {};
    int chroma_flag_l0[kHevcMaxRefs] = {};
    for (int i = 0; i < out->nb_refs[0]; ++i)
        luma_flag_l0[i] = static_cast<int>(rb->u1());
    if (sps.chroma_format_idc != 0) {
        for (int i = 0; i < out->nb_refs[0]; ++i)
            chroma_flag_l0[i] = static_cast<int>(rb->u1());
    }
    for (int i = 0; i < out->nb_refs[0]; ++i) {
        if (luma_flag_l0[i]) {
            const int delta_weight = rb->se();
            if (static_cast<int8_t>(delta_weight) != delta_weight)
                return false;
            out->luma_weight_l0[i] =
                static_cast<int16_t>(luma_default + delta_weight);
            const int offset = rb->se();
            if (static_cast<int8_t>(offset) != offset) return false;
            out->luma_offset_l0[i] = static_cast<int16_t>(offset);
        }
        if (!chroma_flag_l0[i]) continue;
        for (int component = 0; component < 2; ++component) {
            const int delta_weight = rb->se();
            const int delta_offset = rb->se();
            if (static_cast<int8_t>(delta_weight) != delta_weight ||
                delta_offset < -(1 << 17) || delta_offset > (1 << 17))
                return false;
            out->chroma_weight_l0[i][component] = static_cast<int16_t>(
                chroma_default + delta_weight);
            /* The codeword is a delta against the (128 << denom) offset;
             * store the absolute offset in the signed byte domain. */
            out->chroma_offset_l0[i][component] = static_cast<int16_t>(
                std::clamp(delta_offset -
                               ((128 * out->chroma_weight_l0[i][component]) >>
                                out->chroma_log2_weight_denom) +
                               128,
                           -128, 127));
        }
    }
    if (out->slice_type != HEVC_SLICE_B) return true;

    int luma_flag_l1[kHevcMaxRefs] = {};
    int chroma_flag_l1[kHevcMaxRefs] = {};
    for (int i = 0; i < out->nb_refs[1]; ++i)
        luma_flag_l1[i] = static_cast<int>(rb->u1());
    if (sps.chroma_format_idc != 0) {
        for (int i = 0; i < out->nb_refs[1]; ++i)
            chroma_flag_l1[i] = static_cast<int>(rb->u1());
    }
    for (int i = 0; i < out->nb_refs[1]; ++i) {
        if (luma_flag_l1[i]) {
            const int delta_weight = rb->se();
            if (static_cast<int8_t>(delta_weight) != delta_weight)
                return false;
            out->luma_weight_l1[i] =
                static_cast<int16_t>(luma_default + delta_weight);
            const int offset = rb->se();
            if (static_cast<int8_t>(offset) != offset) return false;
            out->luma_offset_l1[i] = static_cast<int16_t>(offset);
        }
        if (!chroma_flag_l1[i]) continue;
        for (int component = 0; component < 2; ++component) {
            const int delta_weight = rb->se();
            const int delta_offset = rb->se();
            if (static_cast<int8_t>(delta_weight) != delta_weight ||
                delta_offset < -(1 << 17) || delta_offset > (1 << 17))
                return false;
            out->chroma_weight_l1[i][component] = static_cast<int16_t>(
                chroma_default + delta_weight);
            out->chroma_offset_l1[i][component] = static_cast<int16_t>(
                std::clamp(delta_offset -
                               ((128 * out->chroma_weight_l1[i][component]) >>
                                out->chroma_log2_weight_denom) +
                               128,
                           -128, 127));
        }
    }
    return !rb->overread();
}

} // namespace

HevcSliceResult parse_slice_header(BitReader* rb, const HevcPps& pps,
                                   const HevcSps& sps, HevcSliceView* view,
                                   HevcSliceHeader* out) {
    /* rb sits after the 2-byte NAL header (the caller parsed it from
     * the raw bytes). */
    out->first_slice_in_pic_flag = static_cast<int>(rb->u1());

    const bool irap = hevc_is_irap(view->nal_type);
    const bool is_idr = hevc_is_idr(view->nal_type);

    /* 7.3.6.1: IRAP pictures carry the no-output flag; a CRA that
     * follows an end-of-sequence acts as a random access point. */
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
        /* IRAP pictures contain only I slices unless SCC curr-pic-ref
         * is in use (outside the contract). */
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
            /* Every slice of a picture must carry the same POC; a
             * mismatch keeps the picture's value. */
            if (!out->first_slice_in_pic_flag && poc != view->poc)
                poc = view->poc;
            view->poc = poc;

            out->short_term_ref_pic_set_sps_flag =
                static_cast<int>(rb->u1());
            int position = rb->bit_pos();
            if (!out->short_term_ref_pic_set_sps_flag) {
                if (!parse_short_term_rps(rb, &out->slice_rps, sps, 1))
                    return HevcSliceResult::Fail;
                out->short_term_rps_idx = -1;
            } else {
                if (!sps.nb_st_rps) return HevcSliceResult::Fail;
                const int index_bits =
                    ceil_log2(static_cast<unsigned>(sps.nb_st_rps));
                const int rps_index =
                    index_bits > 0 ? static_cast<int>(rb->u(index_bits)) : 0;
                if (rps_index >= sps.nb_st_rps) return HevcSliceResult::Fail;
                out->short_term_rps_idx = rps_index;
            }
            out->short_term_ref_pic_set_size = rb->bit_pos() - position;

            position = rb->bit_pos();
            /* An invalid LT RPS does not invalidate the header: the
             * parsed prefix is used and the stream continues. */
            (void)parse_long_term_rps(rb, sps, view->poc,
                                      out->pic_order_cnt_lsb,
                                      &out->long_term_rps);
            out->long_term_ref_pic_set_size = rb->bit_pos() - position;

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

        /* 8.3.1: a temporal-id-0 picture that is not one of the
         * sub-layer non-reference / RASL types seeds the POC MSB
         * state. */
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

            /* 7.4.7.1: the total number of reference pictures is the
             * used ST RPS entries plus the used LT entries. */
            const HevcStRps* st =
                out->short_term_ref_pic_set_sps_flag
                    ? &sps.st_rps[out->short_term_rps_idx]
                    : &out->slice_rps;
            int frame_refs = 0;
            for (int i = 0; i < st->num_delta_pocs; ++i)
                frame_refs += st->used[i] ? 1 : 0;
            for (int i = 0; i < out->long_term_rps.nb_refs; ++i)
                frame_refs += out->long_term_rps.used[i] ? 1 : 0;
            if (!frame_refs) return HevcSliceResult::Fail;

            out->rpl_modification_flag[0] = 0;
            out->rpl_modification_flag[1] = 0;
            if (pps.lists_modification_present_flag && frame_refs > 1) {
                out->rpl_modification_flag[0] =
                    static_cast<int>(rb->u1());
                if (out->rpl_modification_flag[0]) {
                    const int index_bits =
                        ceil_log2(static_cast<unsigned>(frame_refs));
                    for (int i = 0; i < out->nb_refs[0]; ++i)
                        out->list_entry_lx[0][i] =
                            static_cast<int>(rb->u(index_bits));
                }
                if (out->slice_type == HEVC_SLICE_B) {
                    out->rpl_modification_flag[1] =
                        static_cast<int>(rb->u1());
                    if (out->rpl_modification_flag[1]) {
                        const int index_bits =
                            ceil_log2(static_cast<unsigned>(frame_refs));
                        for (int i = 0; i < out->nb_refs[1]; ++i)
                            out->list_entry_lx[1][i] =
                                static_cast<int>(rb->u(index_bits));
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
                if (out->slice_type == HEVC_SLICE_B) {
                    /* collocated_from_l0_flag: 1 selects L0. */
                    out->collocated_list =
                        !static_cast<int>(rb->u1());
                }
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
                if (!parse_pred_weight_table(rb, sps, out))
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
        const unsigned count = rb->ue();
        if (count > static_cast<unsigned>(rb->bits_left()))
            return HevcSliceResult::Fail;
        out->num_entry_point_offsets = static_cast<int>(count);
        if (count > 0) {
            const int offset_length = static_cast<int>(rb->ue()) + 1;
            if (offset_length < 1 || offset_length > 32)
                return HevcSliceResult::Fail;
            for (unsigned i = 0; i < count; ++i) rb->u(offset_length);
        }
    }
    if (pps.slice_header_extension_present_flag) {
        const unsigned length = rb->ue();
        if (static_cast<int64_t>(length) * 8 > rb->bits_left())
            return HevcSliceResult::Fail;
        for (unsigned i = 0; i < length; ++i) rb->u(8);
    }

    out->slice_qp =
        26 + pps.pic_init_qp_minus26 + out->slice_qp_delta;
    if (out->slice_qp > 51 || out->slice_qp < -sps.qp_bd_offset)
        return HevcSliceResult::Fail;

    if (out->slice_segment_addr == 0 && out->dependent_slice_segment_flag)
        return HevcSliceResult::Fail; /* impossible segment address */
    if (rb->overread()) return HevcSliceResult::Fail;

    /* The VA contract counts the slice data byte offset from the NAL
     * header start (the driver's bit reader spans the 2-byte header),
     * after emulation prevention removal, plus the byte_alignment()
     * bit. rb's counter starts after the header, so add those 16 bits. */
    out->slice_data_byte_offset = (rb->bit_pos() + 16 + 1 + 7) / 8;
    return HevcSliceResult::Ok;
}

} // namespace parse
} // namespace ucodec
