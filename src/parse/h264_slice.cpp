// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2003 Michael Niedermayer
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "h264_slice.h"

namespace ucodec {
namespace parse {

namespace {

/* spec slice_type as parsed: 0..4 plain, 5..9 = plain + 5 ("all other
 * slices of the picture use the same type"). Parsed value -> spec/VA
 * enumeration 0=P 1=B 2=I 3=SP 4=SI (FFmpeg golomb_to_pict_type). */
int normalize_slice_type(uint32_t st) {
    if (st > 9) return -1;
    if (st > 4) st -= 5;
    static const int kToVa[5] = {0, 1, 2, 3, 4}; /* P B I SP SI */
    return kToVa[st];
}

bool parse_ref_count(BitReader* rb, int picture_structure,
                     const H264Pps& pps, H264SliceHeader* out) {
    out->ref_count[0] = pps.ref_count[0];
    out->ref_count[1] = pps.ref_count[1];
    if (out->is_i()) {
        out->list_count = 0;
        return true;
    }
    const int max = picture_structure == 3 ? 15 : 31;
    if (rb->u1()) { /* num_ref_idx_active_override_flag */
        out->ref_count[0] = static_cast<int>(rb->ue()) + 1;
        if (out->is_b()) {
            out->ref_count[1] = static_cast<int>(rb->ue()) + 1;
        } else {
            out->ref_count[1] = 1;
        }
    }
    out->list_count = out->is_b() ? 2 : 1;
    if (out->ref_count[0] - 1 > max ||
        (out->list_count == 2 && out->ref_count[1] - 1 > max))
        return false;
    return !rb->overread();
}

bool parse_rplm(BitReader* rb, H264SliceHeader* out) {
    for (int list = 0; list < out->list_count; ++list) {
        out->nb_rplm[list] = 0;
        if (!rb->u1()) continue; /* ref_pic_list_modification_flag */
        for (int index = 0;; ++index) {
            const int op = static_cast<int>(rb->ue());
            if (op == 3) break;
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

bool parse_pred_weight_table(BitReader* rb, const H264Sps& sps,
                             H264SliceHeader* out) {
    out->luma_log2_weight_denom = static_cast<int>(rb->ue());
    if (out->luma_log2_weight_denom > 7) out->luma_log2_weight_denom = 0;
    const int luma_def = 1 << out->luma_log2_weight_denom;
    int chroma_def = 0;
    if (sps.chroma_format_idc) {
        out->chroma_log2_weight_denom = static_cast<int>(rb->ue());
        if (out->chroma_log2_weight_denom > 7)
            out->chroma_log2_weight_denom = 0;
        chroma_def = 1 << out->chroma_log2_weight_denom;
    }
    for (int list = 0; list < 2; ++list) {
        for (int i = 0; i < out->ref_count[list]; ++i) {
            if (rb->u1()) { /* luma_weight_l0/l1_flag */
                out->luma_weight[list][i] = static_cast<int16_t>(rb->se());
                out->luma_offset[list][i] = static_cast<int16_t>(rb->se());
                if (rb->overread()) return false;
                if (out->luma_weight[list][i] != luma_def ||
                    out->luma_offset[list][i] != 0)
                    out->luma_weight_flag[list] = 1;
            } else {
                out->luma_weight[list][i] = static_cast<int16_t>(luma_def);
                out->luma_offset[list][i] = 0;
            }
            if (sps.chroma_format_idc) {
                if (rb->u1()) {
                    for (int j = 0; j < 2; ++j) {
                        out->chroma_weight[list][i][j] =
                            static_cast<int16_t>(rb->se());
                        out->chroma_offset[list][i][j] =
                            static_cast<int16_t>(rb->se());
                        if (rb->overread()) return false;
                        if (out->chroma_weight[list][i][j] != chroma_def ||
                            out->chroma_offset[list][i][j] != 0)
                            out->chroma_weight_flag[list] = 1;
                    }
                } else {
                    for (int j = 0; j < 2; ++j) {
                        out->chroma_weight[list][i][j] =
                            static_cast<int16_t>(chroma_def);
                        out->chroma_offset[list][i][j] = 0;
                    }
                }
            }
        }
        /* spec 7.3.3.1: the l1 loop exists only for B slices (FFmpeg
         * breaks after list0 otherwise) */
        if (!out->is_b()) break;
    }
    return !rb->overread();
}

bool parse_marking(BitReader* rb, int curr_pic_num, int max_pic_num,
                   H264SliceHeader* out) {
    if (out->idr_flag) {
        rb->u1(); /* broken_link_flag (unused by the host layer) */
        out->idr_long_term = rb->u1() != 0;
        out->explicit_ref_marking = true;
        return true;
    }
    out->explicit_ref_marking = rb->u1() != 0;
    if (!out->explicit_ref_marking) return true;
    for (int i = 0; i < 32; ++i) {
        const int op = static_cast<int>(rb->ue());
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
            const int long_arg = static_cast<int>(rb->ue());
            if (long_arg >= 32 ||
                (long_arg >= 16 && op != H264_MMCO_SET_MAX_LONG))
                return false;
            out->mmco[i].long_arg = long_arg;
        }
        if (op > H264_MMCO_LONG) return false;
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
    const int st = normalize_slice_type(rb->ue());
    if (st < 0) return false;
    out->slice_type = st;
    if (out->idr_flag && !out->is_i()) return false;

    out->pps_id = static_cast<int>(rb->ue());
    if (out->pps_id >= 256) return false;

    out->frame_num = static_cast<int>(rb->u(sps.log2_max_frame_num));

    /* Frame-based contract: field_pic_flag parses but is reported - the
     * decoder rejects field streams honestly (they fall through the
     * chain to software). */
    out->picture_structure = 3;
    if (!sps.frame_mbs_only_flag) {
        if (!sps.direct_8x8_inference_flag && out->is_b()) return false;
        if (rb->u1()) { /* field_pic_flag */
            const int bottom = static_cast<int>(rb->u1());
            out->picture_structure = 1 + bottom;
        }
    }
    const int curr_pic_num =
        out->picture_structure == 3
            ? out->frame_num
            : 2 * out->frame_num + 1;
    const int max_pic_num = out->picture_structure == 3
                                ? (1 << sps.log2_max_frame_num)
                                : (1 << (sps.log2_max_frame_num + 1));

    out->idr_pic_id = 0;
    if (out->idr_flag) {
        const uint32_t idr = rb->ue();
        out->idr_pic_id = static_cast<int>(idr);
    }

    out->poc_lsb = 0;
    out->delta_poc_bottom = 0;
    if (sps.poc_type == 0) {
        out->poc_lsb = static_cast<int>(rb->u(sps.log2_max_poc_lsb));
        if (pps.pic_order_present && out->picture_structure == 3)
            out->delta_poc_bottom = static_cast<int>(rb->se());
    }
    out->delta_poc[0] = out->delta_poc[1] = 0;
    if (sps.poc_type == 1 && !sps.delta_pic_order_always_zero_flag) {
        out->delta_poc[0] = static_cast<int>(rb->se());
        if (pps.pic_order_present && out->picture_structure == 3)
            out->delta_poc[1] = static_cast<int>(rb->se());
    }

    out->redundant_pic_count = 0;
    if (pps.redundant_pic_cnt_present)
        out->redundant_pic_count = static_cast<int>(rb->ue());

    out->direct_spatial_mv_pred = 0;
    if (out->is_b()) out->direct_spatial_mv_pred = static_cast<int>(rb->u1());

    if (!parse_ref_count(rb, out->picture_structure, pps, out))
        return false;
    if (!out->is_i() && !parse_rplm(rb, out)) return false;

    if ((pps.weighted_pred && out->is_p()) ||
        (pps.weighted_bipred_idc == 1 && out->is_b())) {
        if (!parse_pred_weight_table(rb, sps, out)) return false;
    }

    if (out->nal_ref_idc &&
        !parse_marking(rb, curr_pic_num, max_pic_num, out))
        return false;

    if (!out->is_i() && pps.cabac) {
        const int idc = static_cast<int>(rb->ue());
        if (idc > 2) return false;
        out->cabac_init_idc = idc;
    }

    const int qp = pps.init_qp + static_cast<int>(rb->se());
    /* 8-bit contract: qp_bd_offset = 0 (FFmpeg's unsigned-wrap check
     * collapses to this for our supported streams). */
    if (qp < 0 || qp > 51) return false;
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
        if (idc != 1) { /* spec: offsets present unless idc == 1 */
            const int a = static_cast<int>(rb->se());
            const int b = static_cast<int>(rb->se());
            if (a < -6 || a > 6 || b < -6 || b > 6) return false;
            out->slice_alpha_c0_offset_div2 = a;
            out->slice_beta_offset_div2 = b;
        }
    }
    if (rb->overread()) return false;
    out->slice_data_bit_offset = 8 + rb->bit_pos();
    return true;
}

} // namespace parse
} // namespace ucodec
