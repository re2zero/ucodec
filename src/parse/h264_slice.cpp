// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 slice header parsing from ITU-T Rec. H.264 7.3.3.
 * See h264_slice.h for the clause map. */
#include "h264_slice.h"

namespace ucodec {
namespace parse {

namespace {

/* Table 7-6: slice_type 0..9; values 5..9 mean "all slices of the
 * picture have the same type as this one". Normalize to 0=P, 1=B,
 * 2=I, 3=SP, 4=SI. */
int normalize_slice_type(uint32_t raw) {
    if (raw > 9) return -1;
    return static_cast<int>(raw > 4 ? raw - 5 : raw);
}

/* 7.3.3.2: the active reference counts and list count. I/SI slices
 * carry no list. */
bool parse_ref_counts(BitReader* rb, int picture_structure,
                      const H264Pps& pps, H264SliceHeader* out) {
    out->ref_count[0] = pps.ref_count[0];
    out->ref_count[1] = pps.ref_count[1];
    if (out->is_i()) {
        out->list_count = 0;
        return true;
    }
    /* Frame pictures address at most 16 references; field pictures
     * may address 32 (7.4.3). */
    const int max_minus_one = picture_structure == 3 ? 15 : 31;
    if (rb->u1()) { /* num_ref_idx_active_override_flag */
        out->ref_count[0] = static_cast<int>(rb->ue()) + 1;
        if (out->is_b())
            out->ref_count[1] = static_cast<int>(rb->ue()) + 1;
        else
            out->ref_count[1] = 1;
    }
    out->list_count = out->is_b() ? 2 : 1;
    if (out->ref_count[0] - 1 > max_minus_one ||
        (out->list_count == 2 &&
         out->ref_count[1] - 1 > max_minus_one))
        return false;
    return !rb->overread();
}

/* 7.3.3.1 ref_pic_list_modification. */
bool parse_list_modification(BitReader* rb, H264SliceHeader* out) {
    for (int list = 0; list < out->list_count; ++list) {
        out->nb_rplm[list] = 0;
        if (!rb->u1()) continue; /* ref_pic_list_modification_flag_lX */
        for (int index = 0;; ++index) {
            const int op = static_cast<int>(rb->ue());
            if (op == 3) break; /* modification_of_pic_nums_idc = 3 */
            if (op > 2) return false;
            if (index >= out->ref_count[list]) return false;
            out->rplm[list][index].op = op;
            out->rplm[list][index].val = static_cast<int>(rb->ue());
            ++out->nb_rplm[list];
        }
        if (rb->overread()) return false;
    }
    return true;
}

/* 7.3.3.2 pred_weight_table. */
bool parse_pred_weight_table(BitReader* rb, const H264Sps& sps,
                             H264SliceHeader* out) {
    out->luma_log2_weight_denom = static_cast<int>(rb->ue());
    if (out->luma_log2_weight_denom > 7) out->luma_log2_weight_denom = 0;
    const int luma_default = 1 << out->luma_log2_weight_denom;
    int chroma_default = 0;
    if (sps.chroma_format_idc) {
        out->chroma_log2_weight_denom = static_cast<int>(rb->ue());
        if (out->chroma_log2_weight_denom > 7)
            out->chroma_log2_weight_denom = 0;
        chroma_default = 1 << out->chroma_log2_weight_denom;
    }
    for (int list = 0; list < 2; ++list) {
        for (int i = 0; i < out->ref_count[list]; ++i) {
            if (rb->u1()) { /* luma_weight_lX_flag */
                out->luma_weight[list][i] =
                    static_cast<int16_t>(rb->se());
                out->luma_offset[list][i] =
                    static_cast<int16_t>(rb->se());
                if (rb->overread()) return false;
                if (out->luma_weight[list][i] != luma_default ||
                    out->luma_offset[list][i] != 0)
                    out->luma_weight_flag[list] = 1;
            } else {
                out->luma_weight[list][i] =
                    static_cast<int16_t>(luma_default);
                out->luma_offset[list][i] = 0;
            }
            if (!sps.chroma_format_idc) continue;
            if (rb->u1()) { /* chroma_weight_lX_flag */
                for (int component = 0; component < 2; ++component) {
                    out->chroma_weight[list][i][component] =
                        static_cast<int16_t>(rb->se());
                    out->chroma_offset[list][i][component] =
                        static_cast<int16_t>(rb->se());
                    if (rb->overread()) return false;
                    if (out->chroma_weight[list][i][component] !=
                            chroma_default ||
                        out->chroma_offset[list][i][component] != 0)
                        out->chroma_weight_flag[list] = 1;
                }
            } else {
                for (int component = 0; component < 2; ++component) {
                    out->chroma_weight[list][i][component] =
                        static_cast<int16_t>(chroma_default);
                    out->chroma_offset[list][i][component] = 0;
                }
            }
        }
        /* The L1 loop exists only for B slices (7.3.3.2). */
        if (!out->is_b()) break;
    }
    return !rb->overread();
}

/* 7.3.3.3 dec_ref_pic_marking. `curr_pic_num`/`max_pic_num` are the
 * slice's FrameNum or FieldNum values (7.4.3.3). */
bool parse_ref_marking(BitReader* rb, int curr_pic_num, int max_pic_num,
                       H264SliceHeader* out) {
    if (out->idr_flag) {
        rb->u1(); /* no_output_of_prior_pics_flag */
        out->idr_long_term = rb->u1() != 0;
        out->explicit_ref_marking = true;
        return true;
    }
    out->explicit_ref_marking = rb->u1() != 0; /* adaptive_ref_pic_marking */
    if (!out->explicit_ref_marking) return true;
    for (int i = 0; i < 32; ++i) {
        const int op = static_cast<int>(rb->ue());
        if (op > H264_MMCO_LONG) return false;
        out->mmco[i].op = op;
        out->mmco[i].short_pic_num = 0;
        out->mmco[i].long_arg = 0;
        if (op == H264_MMCO_SHORT2UNUSED || op == H264_MMCO_SHORT2LONG) {
            out->mmco[i].short_pic_num =
                (curr_pic_num - static_cast<int>(rb->ue()) - 1) &
                (max_pic_num - 1);
        }
        if (op == H264_MMCO_SHORT2LONG || op == H264_MMCO_LONG2UNUSED ||
            op == H264_MMCO_SET_MAX_LONG || op == H264_MMCO_LONG) {
            const int arg = static_cast<int>(rb->ue());
            /* long-term frame indices are 0..15; MMCO4 sets the cap and
             * may address up to 31. */
            if (arg >= 32 || (arg >= 16 && op != H264_MMCO_SET_MAX_LONG))
                return false;
            out->mmco[i].long_arg = arg;
        }
        if (op == H264_MMCO_END) break;
        out->nb_mmco = i + 1;
    }
    return !rb->overread();
}

} // namespace

bool parse_slice_header(BitReader* rb, int nal_type, int nal_ref_idc,
                        const H264Pps& pps, const H264Sps& sps,
                        H264SliceHeader* out) {
    out->nal_type = nal_type;
    out->nal_ref_idc = nal_ref_idc;
    out->idr_flag = nal_type == 5;

    out->first_mb_in_slice = static_cast<int>(rb->ue());
    const int slice_type = normalize_slice_type(rb->ue());
    if (slice_type < 0) return false;
    out->slice_type = slice_type;
    /* An IDR picture contains only I or SI slices (7.4.3). */
    if (out->idr_flag && !out->is_i()) return false;

    out->pps_id = static_cast<int>(rb->ue());
    if (out->pps_id >= 256) return false;

    out->frame_num = static_cast<int>(rb->u(sps.log2_max_frame_num));

    /* Frame-based contract: field_pic_flag still parses bit-exactly so
     * the caller can report the stream shape honestly. */
    out->picture_structure = 3;
    if (!sps.frame_mbs_only_flag) {
        if (!sps.direct_8x8_inference_flag && out->is_b()) return false;
        if (rb->u1()) { /* field_pic_flag */
            const int bottom = static_cast<int>(rb->u1());
            out->picture_structure = 1 + bottom;
        }
    }
    const bool frame_picture = out->picture_structure == 3;
    const int curr_pic_num =
        frame_picture ? out->frame_num : 2 * out->frame_num + 1;
    const int max_pic_num =
        frame_picture ? (1 << sps.log2_max_frame_num)
                      : (1 << (sps.log2_max_frame_num + 1));

    out->idr_pic_id = 0;
    if (out->idr_flag) out->idr_pic_id = static_cast<int>(rb->ue());

    out->poc_lsb = 0;
    out->delta_poc_bottom = 0;
    if (sps.poc_type == 0) {
        out->poc_lsb = static_cast<int>(rb->u(sps.log2_max_poc_lsb));
        if (pps.pic_order_present && frame_picture)
            out->delta_poc_bottom = static_cast<int>(rb->se());
    }
    out->delta_poc[0] = out->delta_poc[1] = 0;
    if (sps.poc_type == 1 && !sps.delta_pic_order_always_zero_flag) {
        out->delta_poc[0] = static_cast<int>(rb->se());
        if (pps.pic_order_present && frame_picture)
            out->delta_poc[1] = static_cast<int>(rb->se());
    }

    out->redundant_pic_count = 0;
    if (pps.redundant_pic_cnt_present)
        out->redundant_pic_count = static_cast<int>(rb->ue());

    out->direct_spatial_mv_pred = 0;
    if (out->is_b())
        out->direct_spatial_mv_pred = static_cast<int>(rb->u1());

    if (!parse_ref_counts(rb, out->picture_structure, pps, out))
        return false;
    if (!out->is_i() && !parse_list_modification(rb, out)) return false;

    if ((pps.weighted_pred && out->is_p()) ||
        (pps.weighted_bipred_idc == 1 && out->is_b())) {
        if (!parse_pred_weight_table(rb, sps, out)) return false;
    }

    if (out->nal_ref_idc &&
        !parse_ref_marking(rb, curr_pic_num, max_pic_num, out))
        return false;

    if (!out->is_i() && pps.cabac) {
        const int idc = static_cast<int>(rb->ue());
        if (idc > 2) return false;
        out->cabac_init_idc = idc;
    }

    const int qp = pps.init_qp + static_cast<int>(rb->se());
    if (qp < 0 || qp > 51) return false; /* 8-bit contract: QpBdOffset = 0 */
    out->qp = qp;
    if (out->slice_type == 3) rb->u1(); /* sp_for_switch_flag */
    if (out->slice_type == 3 || out->slice_type == 4)
        rb->se(); /* slice_qs_delta */

    out->disable_deblocking_filter_idc = 0;
    out->slice_alpha_c0_offset_div2 = 0;
    out->slice_beta_offset_div2 = 0;
    if (pps.deblocking_filter_parameters_present) {
        const int idc = static_cast<int>(rb->ue());
        if (idc > 2) return false;
        out->disable_deblocking_filter_idc = idc;
        if (idc != 1) { /* offsets absent when filtering is disabled */
            const int alpha = static_cast<int>(rb->se());
            const int beta = static_cast<int>(rb->se());
            if (alpha < -6 || alpha > 6 || beta < -6 || beta > 6)
                return false;
            out->slice_alpha_c0_offset_div2 = alpha;
            out->slice_beta_offset_div2 = beta;
        }
    }
    if (rb->overread()) return false;
    out->slice_data_bit_offset = 8 + rb->bit_pos();
    return true;
}

} // namespace parse
} // namespace ucodec
