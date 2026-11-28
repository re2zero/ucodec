// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2012-2013 Guillaume Martres
// SPDX-FileCopyrightText: 2012-2013 Mickael Raulet
// SPDX-FileCopyrightText: 2012-2013 Gildas Cocherel
// SPDX-FileCopyrightText: 2013 Vittorio Giovara
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "hevc_ps.h"

#include "../common/uc_log.h"

#include <algorithm>

namespace ucodec {
namespace parse {

namespace {

/* The spec default scaling lists (FFmpeg hevc_ps.c). */
const uint8_t kDefaultScalingListIntra[64] = {
    16, 16, 16, 16, 17, 18, 21, 24, 16, 16, 16, 16, 17, 19, 22, 25,
    16, 16, 17, 18, 20, 22, 25, 29, 16, 16, 18, 21, 24, 27, 31, 36,
    17, 17, 20, 24, 30, 35, 41, 47, 18, 19, 22, 27, 35, 44, 54, 65,
    21, 22, 25, 31, 41, 54, 70, 88, 24, 25, 29, 36, 47, 65, 88, 115};
const uint8_t kDefaultScalingListInter[64] = {
    16, 16, 16, 16, 17, 18, 20, 24, 16, 16, 16, 17, 18, 20, 24, 25,
    16, 16, 17, 18, 20, 24, 25, 28, 16, 17, 18, 20, 24, 25, 28, 33,
    17, 18, 20, 24, 25, 28, 33, 41, 18, 20, 24, 25, 28, 33, 41, 54,
    20, 24, 25, 28, 33, 41, 54, 71, 24, 25, 28, 33, 41, 54, 71, 91};

} // namespace

void HevcScalingList::set_defaults() {
    for (int m = 0; m < 6; ++m) {
        std::memset(sl[0][m], 16, 16);
        sl_dc[0][m] = 16;
        sl_dc[1][m] = 16;
        std::memcpy(sl[1][m],
                    m < 3 ? kDefaultScalingListIntra : kDefaultScalingListInter,
                    64);
        std::memcpy(sl[2][m],
                    m < 3 ? kDefaultScalingListIntra : kDefaultScalingListInter,
                    64);
        std::memcpy(sl[3][m],
                    m < 3 ? kDefaultScalingListIntra : kDefaultScalingListInter,
                    64);
    }
}

namespace {

/* Diagonal scan positions (hevc_data.c) for scaling-list coefficients. */
const uint8_t kDiagScan4x4X[16] = {0, 0, 1, 0, 1, 2, 0, 1,
                                   2, 3, 1, 2, 3, 2, 3, 3};
const uint8_t kDiagScan4x4Y[16] = {0, 1, 0, 2, 1, 0, 3, 2,
                                   1, 0, 3, 2, 1, 3, 2, 3};
const uint8_t kDiagScan8x8X[64] = {
    0, 0, 1, 0, 1, 2, 0, 1, 2, 3, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 5, 0, 1, 2,
    3, 4, 5, 6, 0, 1, 2, 3, 4, 5, 6, 7, 1, 2, 3, 4, 5, 6, 7, 2, 3, 4, 5, 6,
    7, 3, 4, 5, 6, 7, 4, 5, 6, 7, 5, 6, 7, 6, 7, 7};
const uint8_t kDiagScan8x8Y[64] = {
    0, 1, 0, 2, 1, 0, 4, 3, 2, 1, 0, 5, 4, 3, 2, 1, 0, 6, 5, 4, 3, 2, 1, 0,
    7, 6, 5, 4, 3, 2, 1, 0, 7, 6, 5, 4, 3, 2, 1, 7, 6, 5, 4, 3, 2, 7, 6, 5,
    4, 3, 7, 6, 5, 4, 7, 6, 5, 4, 7, 6, 5, 7, 6, 7};

int sub_width_c(int idc) {
    static const int t[4] = {1, 2, 2, 1};
    return t[idc & 3];
}
int sub_height_c(int idc) {
    static const int t[4] = {1, 2, 1, 1};
    return t[idc & 3];
}

/* av_ceil_log2 shape. */
int ceil_log2(unsigned v) {
    int bits = 0;
    while ((1u << bits) < v) ++bits;
    return bits;
}

/* FFmpeg decode_profile_tier_level: the payload between the profile
 * markers is bit-skipped in the exact conditional order (the reserved
 * bit count depends on profile_idc / compatibility flags). */
bool decode_ptl_common(BitReader* rb, HevcPtl* ptl) {
    ptl->profile_space = static_cast<int>(rb->u(2));
    ptl->tier_flag = static_cast<int>(rb->u1());
    ptl->profile_idc = static_cast<int>(rb->u(5));

    uint8_t compat[32];
    for (int i = 0; i < 32; ++i) compat[i] = static_cast<uint8_t>(rb->u1());
    if (ptl->profile_idc == 0) {
        for (int i = 1; i < 32; ++i)
            if (compat[i]) {
                ptl->profile_idc = i;
                break;
            }
    }
    ptl->progressive_source_flag = static_cast<int>(rb->u1());
    ptl->interlaced_source_flag = static_cast<int>(rb->u1());
    rb->u1(); /* non_packed_constraint_flag */
    rb->u1(); /* frame_only_constraint_flag */

    const auto idc_matches = [&](int idc) {
        return ptl->profile_idc == idc || compat[idc];
    };
    if (idc_matches(4) || idc_matches(5) || idc_matches(6) ||
        idc_matches(7) || idc_matches(8) || idc_matches(9) ||
        idc_matches(10)) {
        rb->u1(); /* max_12bit */
        rb->u1(); /* max_10bit */
        rb->u1(); /* max_8bit */
        rb->u1(); /* max_422chroma */
        rb->u1(); /* max_420chroma */
        rb->u1(); /* max_monochrome */
        rb->u1(); /* intra */
        rb->u1(); /* one_picture_only */
        rb->u1(); /* lower_bit_rate */
        if (idc_matches(5) || idc_matches(9) || idc_matches(10)) {
            rb->u1(); /* max_14bit */
            rb->u(33);
        } else {
            rb->u(34);
        }
    } else if (idc_matches(2)) {
        rb->u(7);
        rb->u1(); /* one_picture_only */
        rb->u(35);
    } else {
        rb->u(43);
    }
    if (idc_matches(1) || idc_matches(2) || idc_matches(3) ||
        idc_matches(4) || idc_matches(5) || idc_matches(9)) {
        rb->u1(); /* inbld_flag */
    } else {
        rb->u1(); /* reserved */
    }
    return !rb->overread();
}

/* FFmpeg parse_ptl: common PTL + level + the per-sub-layer
 * continuation (interleaved presence flags, reserved 2-bit tail for
 * the remaining layers, then per-layer PTL/level payloads). */
bool decode_ptl(BitReader* rb, HevcPtl* ptl, int max_sub_layers) {
    if (!decode_ptl_common(rb, ptl) || rb->overread())
        return false;
    if (rb->bits_left() <
        8 + 16 * static_cast<int>(max_sub_layers - 1 > 0))
        return false;
    ptl->level_idc = static_cast<int>(rb->u(8));
    if (max_sub_layers <= 1) return true;
    uint8_t profile_present[7] = {}, level_present[7] = {};
    for (int i = 0; i < max_sub_layers - 1; ++i) {
        profile_present[i] = static_cast<uint8_t>(rb->u1());
        level_present[i] = static_cast<uint8_t>(rb->u1());
    }
    for (int i = max_sub_layers - 1; i < 8; ++i) rb->u(2);
    for (int i = 0; i < max_sub_layers - 1; ++i) {
        if (profile_present[i] &&
            !decode_ptl_common(rb, ptl)) /* sub-layer PTL shape */
            return false;
        if (level_present[i]) rb->u(8);
    }
    return !rb->overread();
}

/* FFmpeg decode_hrd + decode_sublayer_hrd: pure bit skipping for the
 * host (HRD content feeds nothing in the VA contract). */
bool decode_hrd(BitReader* rb, int common_inf_present,
                int max_sublayers) {
    int nal_present = 0, vcl_present = 0, sub_pic = 0;
    if (common_inf_present) {
        nal_present = static_cast<int>(rb->u1());
        vcl_present = static_cast<int>(rb->u1());
        if (nal_present || vcl_present) {
            sub_pic = static_cast<int>(rb->u1());
            if (sub_pic) {
                rb->u(8); /* tick_divisor_minus2 */
                rb->u(5); /* du_cpb_removal_delay_increment_length_minus1 */
                rb->u1(); /* sub_pic_cpb_params_in_pic_timing_sei_flag */
                rb->u(5); /* dpb_output_delay_du_length_minus1 */
            }
            rb->u(4); /* bit_rate_scale */
            rb->u(4); /* cpb_size_scale */
            if (sub_pic) rb->u(4); /* cpb_size_du_scale */
            rb->u(5); /* initial_cpb_removal_delay_length_minus1 */
            rb->u(5); /* au_cpb_removal_delay_length_minus1 */
            rb->u(5); /* dpb_output_delay_length_minus1 */
        }
    }
    for (int i = 0; i < max_sublayers; ++i) {
        const int fixed_general = static_cast<int>(rb->u1());
        int fixed_within = fixed_general;
        int low_delay = 0;
        if (!fixed_general) fixed_within = static_cast<int>(rb->u1());
        uint32_t cpb_cnt_minus1 = 0;
        if (fixed_within) {
            rb->ue(); /* elemental_duration_in_tc_minus1 */
        } else {
            low_delay = static_cast<int>(rb->u1());
        }
        if (!low_delay) {
            cpb_cnt_minus1 = rb->ue();
            if (cpb_cnt_minus1 > 31) return false;
        }
        const int nb_cpb = static_cast<int>(cpb_cnt_minus1) + 1;
        for (int which = 0; which < 2; ++which) {
            if ((which ? vcl_present : nal_present) == 0) continue;
            for (int c = 0; c < nb_cpb; ++c) {
                rb->ue(); /* bit_rate_value_minus1 */
                rb->ue(); /* cpb_size_value_minus1 */
                if (sub_pic) {
                    rb->ue(); /* cpb_size_du_value_minus1 */
                    rb->ue(); /* bit_rate_du_value_minus1 */
                }
                rb->u1(); /* cbr_flag */
            }
        }
    }
    return !rb->overread();
}

/* FFmpeg scaling_list_data. */
bool scaling_list_data(BitReader* rb, HevcScalingList* sl) {
    for (int size_id = 0; size_id < 4; ++size_id) {
        for (int matrix_id = 0; matrix_id < 6;
             matrix_id += (size_id == 3) ? 3 : 1) {
            const int pred_mode = static_cast<int>(rb->u1());
            if (!pred_mode) {
                const uint32_t delta = rb->ue();
                if (delta) {
                    const int step = static_cast<int>(
                        delta * static_cast<unsigned>((size_id == 3) ? 3 : 1));
                    if (matrix_id < static_cast<int>(delta)) return false;
                    std::memcpy(sl->sl[size_id][matrix_id],
                                sl->sl[size_id][matrix_id - step],
                                size_id > 0 ? 64u : 16u);
                    if (size_id > 1)
                        sl->sl_dc[size_id - 2][matrix_id] =
                            sl->sl_dc[size_id - 2][matrix_id - step];
                }
            } else {
                int next_coef = 8;
                const int coef_num = std::min(64, 1 << (4 + (size_id << 1)));
                if (size_id > 1) {
                    const int dc_minus8 = rb->se();
                    if (dc_minus8 < -7 || dc_minus8 > 247) return false;
                    next_coef = dc_minus8 + 8;
                    sl->sl_dc[size_id - 2][matrix_id] =
                        static_cast<uint8_t>(next_coef);
                }
                for (int i = 0; i < coef_num; ++i) {
                    const int pos =
                        size_id == 0
                            ? 4 * kDiagScan4x4Y[i] + kDiagScan4x4X[i]
                            : 8 * kDiagScan8x8Y[i] + kDiagScan8x8X[i];
                    const int delta = rb->se();
                    next_coef = static_cast<int>(
                        (next_coef + 256u +
                         static_cast<unsigned>(delta)) %
                        256u);
                    sl->sl[size_id][matrix_id][pos] =
                        static_cast<uint8_t>(next_coef);
                }
            }
        }
    }
    return !rb->overread();
}

/* FFmpeg ff_h2645_decode_common_vui_params (shape kept bit-exact; the
 * colour description is recorded for the P1-6 tracker). */
void parse_common_vui(BitReader* rb, HevcSps* sps) {
    if (rb->u1()) { /* aspect_ratio_info_present */
        if (rb->u(8) == 255) {
            rb->u(16);
            rb->u(16);
        }
    }
    if (rb->u1()) rb->u1(); /* overscan_appropriate */
    if (rb->u1()) {         /* video_signal_type */
        sps->video_signal_type_present = 1;
        sps->video_format = static_cast<int>(rb->u(3));
        sps->video_full_range_flag = static_cast<int>(rb->u1());
        if (rb->u1()) {     /* colour_description */
            sps->colour_description_present = 1;
            sps->colour_primaries = static_cast<int>(rb->u(8));
            sps->transfer_characteristics = static_cast<int>(rb->u(8));
            sps->matrix_coefficients = static_cast<int>(rb->u(8));
        }
    }
    if (rb->u1()) { /* chroma_loc_info */
        rb->ue();
        rb->ue();
    }
}

/* FFmpeg decode_vui (HEVC tail): returns the default display window
 * via the alternate-header detection shape. */
bool parse_sps_vui(BitReader* rb, HevcSps* sps, HevcWindow* def_disp) {
    parse_common_vui(rb, sps);
    rb->u1(); /* neutral_chroma_indication_flag */
    rb->u1(); /* field_seq_flag */
    rb->u1(); /* frame_field_info_present_flag */

    const bool def_disp_flag =
        (rb->bits_left() >= 68 && rb->peek(21) == 0x100000)
            ? false
            : rb->u1() != 0;
    if (def_disp_flag) {
        def_disp->left =
            rb->ue() * static_cast<unsigned>(sub_width_c(sps->chroma_format_idc));
        def_disp->right =
            rb->ue() * static_cast<unsigned>(sub_width_c(sps->chroma_format_idc));
        def_disp->top = rb->ue() *
                        static_cast<unsigned>(sub_height_c(sps->chroma_format_idc));
        def_disp->bottom = rb->ue() *
                           static_cast<unsigned>(sub_height_c(sps->chroma_format_idc));
    }
    if (rb->u1()) { /* vui_timing_info_present */
        rb->u(32);  /* num_units_in_tick */
        rb->u(32);  /* time_scale */
        if (rb->u1()) rb->ue(); /* poc_proportional_to_timing */
        if (rb->u1() &&         /* hrd_parameters_present */
            !decode_hrd(rb, 1, sps->max_sub_layers))
            return false;
    }
    if (rb->u1()) { /* bitstream_restriction */
        rb->u1();   /* tiles_fixed_structure */
        rb->u1();   /* motion_vectors_over_pic_boundaries */
        rb->u1();   /* restricted_ref_pic_lists */
        rb->ue();   /* min_spatial_segmentation_idc */
        rb->ue();   /* max_bytes_per_pic_denom */
        rb->ue();   /* max_bits_per_min_cu_denom */
        rb->ue();   /* log2_max_mv_length_horizontal */
        rb->ue();   /* log2_max_mv_length_vertical */
    }
    return !rb->overread();
}

/* FFmpeg pps_range_extensions (parsed for bit positioning + markers;
 * the VA contract does not carry rext buffers). */
bool parse_pps_range_extensions(BitReader* rb, HevcPps* pps,
                                const HevcSps& sps) {
    if (pps->transform_skip_enabled_flag) rb->ue();
    rb->u1(); /* cross_component_prediction_enabled_flag */
    if (rb->u1()) { /* chroma_qp_offset_list_enabled */
        rb->ue(); /* diff_cu_chroma_qp_offset_depth (FFmpeg reads the
                     depth before the list length) */
        if (rb->overread()) return true; /* truncated: keep (FFmpeg) */
        const unsigned len_minus1 = rb->ue();
        if (len_minus1 > 5) return false;
        for (unsigned i = 0; i <= len_minus1; ++i) {
            rb->se(); /* cb_qp_offset_list */
            rb->se(); /* cr_qp_offset_list */
        }
    }
    const unsigned sao_luma = rb->ue();
    const unsigned sao_chroma = rb->ue();
    if (rb->overread()) return true; /* truncated: keep (FFmpeg) */
    if (sao_luma > static_cast<unsigned>(std::max(sps.bit_depth - 10, 0)) ||
        sao_chroma >
            static_cast<unsigned>(std::max(sps.bit_depth_chroma - 10, 0)))
        return false;
    return true;
}

/* FFmpeg colour_mapping_octants: the recursive layer-scaling colour
 * reshaper table. Position-only - the host consumes none of it. */
void colour_mapping_octants(BitReader* rb, HevcPps* pps, int inp_depth,
                            int idx_y, int idx_cb, int idx_cr,
                            int inp_length) {
    const int part_num_y = 1 << pps->cm_y_part_num_log2;
    const int split_octant =
        inp_depth < pps->cm_octant_depth ? static_cast<int>(rb->u1()) : 0;
    if (split_octant) {
        for (int k = 0; k < 2; ++k)
            for (int m = 0; m < 2; ++m)
                for (int n = 0; n < 2; ++n)
                    colour_mapping_octants(rb, pps, inp_depth + 1,
                                           idx_y + part_num_y * k *
                                                       inp_length / 2,
                                           idx_cb + m * inp_length / 2,
                                           idx_cr + n * inp_length / 2,
                                           inp_length / 2);
        return;
    }
    for (int i = 0; i < part_num_y; ++i) {
        for (int j = 0; j < 4; ++j) {
            if (!rb->u1()) continue; /* coded_res_flag */
            for (int c = 0; c < 3; ++c) {
                const unsigned res_coeff_q = rb->ue();
                const int cm_res_bits =
                    std::max(0, 10 + pps->luma_bit_depth_cm_input -
                                    pps->luma_bit_depth_cm_output -
                                    pps->cm_res_quant_bits -
                                    pps->cm_delta_flc_bits);
                const unsigned res_coeff_r =
                    cm_res_bits ? rb->u(cm_res_bits) : 0;
                if (res_coeff_q || res_coeff_r) rb->u1();
            }
        }
    }
}

/* FFmpeg pps_multilayer_extension (layer-scaling shape; validated
 * against the SPS's VPS exactly like FFmpeg). An overread mid-payload
 * abandons the rest and keeps the PPS (the FFmpeg tail shape - the
 * desynced reads of a truncated extension land the same fields the
 * wrapper's parser keeps). */
bool parse_pps_multilayer_extension(BitReader* rb, HevcPps* pps,
                                    const HevcSps& sps,
                                    const HevcParamSets* ps) {
    pps->poc_reset_info_present_flag = static_cast<int>(rb->u1());
    pps->pps_infer_scaling_list_flag = static_cast<int>(rb->u1());
    if (pps->pps_infer_scaling_list_flag) rb->u(6); /* ref_layer_id */
    const unsigned nref = rb->ue();
    if (rb->overread()) return true; /* truncated: keep (FFmpeg) */
    if (nref > static_cast<unsigned>(ps->vps_max_layers(sps.vps_id) - 1))
        return false;
    pps->num_ref_loc_offsets = static_cast<int>(nref);
    for (unsigned i = 0; i < nref; ++i) {
        rb->u(6); /* ref_loc_offset_layer_id */
        if (rb->u1()) { /* scaled_ref_layer_offset_present */
            rb->se();   /* left */ rb->se(); /* top */
            rb->se();   /* right */ rb->se(); /* bottom */
        }
        if (rb->u1()) { /* ref_region_offset_present */
            rb->se();   /* left */ rb->se(); /* top */
            rb->se();   /* right */ rb->se(); /* bottom */
        }
        if (rb->u1()) { /* resample_phase_set_present */
            rb->ue();   /* phase_hor_luma */ rb->ue(); /* phase_ver_luma */
            rb->ue();   /* phase_hor_chroma */ rb->ue(); /* phase_ver_chroma */
        }
    }
    pps->colour_mapping_enabled_flag = static_cast<int>(rb->u1());
    if (pps->colour_mapping_enabled_flag) {
        /* FFmpeg colour_mapping_table */
        const unsigned nref_cm = rb->ue() + 1;
        if (rb->overread()) return true; /* truncated: keep */
        if (nref_cm > 62) return false;
        for (unsigned i = 0; i < nref_cm; ++i) rb->u(6);
        pps->cm_octant_depth = static_cast<int>(rb->u(2));
        pps->cm_y_part_num_log2 = static_cast<int>(rb->u(2));
        pps->luma_bit_depth_cm_input = static_cast<int>(rb->ue()) + 8;
        rb->ue(); /* chroma_bit_depth_cm_input */
        pps->luma_bit_depth_cm_output = static_cast<int>(rb->ue()) + 8;
        rb->ue(); /* chroma_bit_depth_cm_output */
        pps->cm_res_quant_bits = static_cast<int>(rb->u(2));
        pps->cm_delta_flc_bits = static_cast<int>(rb->u(2)) + 1;
        if (pps->cm_octant_depth == 1) {
            rb->se(); /* cm_adapt_threshold_u_delta */
            rb->se(); /* cm_adapt_threshold_v_delta */
        }
        colour_mapping_octants(rb, pps, 0, 0, 0, 0,
                               1 << pps->cm_octant_depth);
    }
    return true;
}

/* FFmpeg pps_3d_extension + delta_dlt: the depth lookup table shape,
 * position-only. Overread mid-table abandons the rest (kept PPS, the
 * FFmpeg tail shape). */
bool parse_pps_3d_extension(BitReader* rb, HevcPps* pps) {
    pps->pps_3d_dlts_present_flag = static_cast<int>(rb->u1());
    if (!pps->pps_3d_dlts_present_flag || rb->overread()) return true;
    pps->pps_depth_layers_minus1 = static_cast<int>(rb->u(6));
    const int depth_bits = static_cast<int>(rb->u(4)) + 8;
    for (int i = 0; i <= pps->pps_depth_layers_minus1 && !rb->overread();
         ++i) {
        if (!rb->u1()) continue; /* dlt_flag[i] */
        if (rb->u1()) continue;  /* dlt_pred_flag[i] */
        if (rb->u1()) {          /* dlt_val_flags_present_flag[i] */
            for (int j = 0; j < (1 << depth_bits) && !rb->overread(); ++j)
                rb->u1();
        } else {
            /* FFmpeg delta_dlt */
            const unsigned num_val = rb->u(depth_bits);
            unsigned max_diff = 0;
            int len = 1;
            int min_diff_minus1 = -1;
            if (rb->overread()) return true;
            if (num_val > 1) max_diff = rb->u(depth_bits);
            if (num_val > 2 && max_diff) {
                len = 32 - __builtin_clz(max_diff);
                min_diff_minus1 = static_cast<int>(rb->u(len));
            }
            if (max_diff >
                static_cast<unsigned>(min_diff_minus1 + 1)) {
                len = 32 - __builtin_clz(
                                max_diff -
                                static_cast<unsigned>(min_diff_minus1 + 1));
                for (unsigned k = 1; k < num_val && !rb->overread(); ++k)
                    rb->u(len);
            }
        }
    }
    return true;
}

/* FFmpeg pps_scc_extension. */
bool parse_pps_scc_extension(BitReader* rb, HevcPps* pps,
                             const HevcSps& sps) {
    pps->pps_curr_pic_ref_enabled_flag = static_cast<int>(rb->u1());
    if (rb->u1()) { /* residual_adaptive_colour_transform_enabled */
        pps->pps_slice_act_qp_offsets_present_flag =
            static_cast<int>(rb->u1());
        const int act_y = rb->se() - 5;
        const int act_cb = rb->se() - 5;
        const int act_cr = rb->se() - 3;
        if (rb->overread()) return true; /* truncated: keep (FFmpeg) */
        if (act_y <= -12 || act_y >= 12 || act_cb <= -12 ||
            act_cb >= 12 || act_cr <= -12 || act_cr >= 12)
            return false;
    }
    if (rb->u1()) { /* pps_palette_predictor_initializers_present */
        const unsigned n = rb->ue();
        if (rb->overread()) return true; /* truncated: keep (FFmpeg) */
        if (n > 0) {
            if (n > 128) return false;
            pps->pps_num_palette_predictor_initializers =
                static_cast<int>(n);
            const int monochrome = static_cast<int>(rb->u1());
            const int luma_bd = static_cast<int>(rb->ue()) + 8;
            if (luma_bd != sps.bit_depth) return false;
            int chroma_bd = 0;
            if (!monochrome) {
                chroma_bd = static_cast<int>(rb->ue()) + 8;
                if (chroma_bd != sps.bit_depth_chroma) return false;
            }
            const int comps = monochrome ? 1 : 3;
            for (int c = 0; c < comps; ++c)
                for (unsigned k = 0; k < n; ++k)
                    rb->u(c ? chroma_bd : luma_bd);
        }
    }
    rb->u(2); /* motion_vector_resolution_control_idc */
    rb->u1(); /* intra_boundary_filtering_disabled_flag */
    return true;
}

} // namespace

bool parse_hevc_nal_header(BitReader* rb, HevcNalHeader* out) {
    out->forbidden_zero = static_cast<int>(rb->u1());
    out->type = static_cast<int>(rb->u(6));
    out->layer_id = static_cast<int>(rb->u(6));
    out->temporal_id_plus1 = static_cast<int>(rb->u(3));
    return out->forbidden_zero == 0 && out->temporal_id_plus1 >= 1 &&
           !rb->overread();
}

bool parse_short_term_rps(BitReader* rb, HevcStRps* rps, const HevcSps& sps,
                          int is_slice_header) {
    /* FFmpeg: the predict flag exists when the RPS is not the SPS's
     * first (array entries) and the SPS has any. */
    const ptrdiff_t sps_index = rps - sps.st_rps;
    const bool may_predict = is_slice_header
                                 ? sps.nb_st_rps > 0
                                 : sps_index > 0 && sps.nb_st_rps > 0;
    rps->rps_predict = may_predict ? static_cast<int>(rb->u1()) : 0;

    if (rps->rps_predict) {
        const HevcStRps* ridx;
        if (is_slice_header) {
            rps->delta_idx = rb->ue() + 1;
            if (rps->delta_idx > static_cast<unsigned>(sps.nb_st_rps))
                return false;
            ridx = &sps.st_rps[sps.nb_st_rps - rps->delta_idx];
            rps->rps_idx_num_delta_pocs = ridx->num_delta_pocs;
        } else {
            const int idx = static_cast<int>(sps_index);
            if (idx <= 0) return false;
            ridx = &sps.st_rps[idx - 1];
        }
        rps->delta_rps_sign = static_cast<int>(rb->u1());
        rps->abs_delta_rps = rb->ue() + 1;
        if (rps->abs_delta_rps > 32768) return false;
        const int delta_rps = (1 - (rps->delta_rps_sign << 1)) *
                              static_cast<int>(rps->abs_delta_rps);

        int k0 = 0, k = 0;
        for (int i = 0; i <= ridx->num_delta_pocs; ++i) {
            const int used = static_cast<int>(rb->u1());
            int use_delta = 0;
            if (!used) use_delta = static_cast<int>(rb->u1());
            if (used || use_delta) {
                if (k >= 32) return false;
                rps->delta_poc[k] =
                    i < ridx->num_delta_pocs ? delta_rps + ridx->delta_poc[i]
                                             : delta_rps;
                rps->used[k] = static_cast<uint8_t>(used);
                if (rps->delta_poc[k] < 0) ++k0;
                ++k;
            }
        }
        rps->num_delta_pocs = k;
        rps->num_negative_pics = k0;
        /* insertion sort ascending, then flip the negative prefix to
         * largest-first (FFmpeg order). */
        for (int i = 1; i < rps->num_delta_pocs; ++i) {
            const int32_t dp = rps->delta_poc[i];
            const uint8_t u = rps->used[i];
            for (int j = i - 1; j >= 0 && dp < rps->delta_poc[j]; --j) {
                rps->delta_poc[j + 1] = rps->delta_poc[j];
                rps->used[j + 1] = rps->used[j];
                rps->delta_poc[j] = dp;
                rps->used[j] = u;
            }
        }
        for (int i = 0; i < (rps->num_negative_pics >> 1); ++i) {
            const int j = rps->num_negative_pics - 1 - i;
            std::swap(rps->delta_poc[i], rps->delta_poc[j]);
            std::swap(rps->used[i], rps->used[j]);
        }
    } else {
        rps->num_negative_pics = static_cast<int>(rb->ue());
        const int nb_positive = static_cast<int>(rb->ue());
        if (rps->num_negative_pics >= kHevcMaxRefs ||
            nb_positive >= kHevcMaxRefs)
            return false;
        rps->num_delta_pocs = rps->num_negative_pics + nb_positive;
        if (rps->num_delta_pocs) {
            uint32_t prev = 0;
            for (int i = 0; i < rps->num_negative_pics; ++i) {
                const uint32_t delta = rb->ue() + 1;
                if (delta < 1 || delta > 32768) return false;
                prev -= delta;
                rps->delta_poc[i] = static_cast<int32_t>(prev);
                rps->used[i] = static_cast<uint8_t>(rb->u1());
            }
            prev = 0;
            for (int i = 0; i < nb_positive; ++i) {
                const uint32_t delta = rb->ue() + 1;
                if (delta < 1 || delta > 32768) return false;
                prev += delta;
                rps->delta_poc[rps->num_negative_pics + i] =
                    static_cast<int32_t>(prev);
                rps->used[rps->num_negative_pics + i] =
                    static_cast<uint8_t>(rb->u1());
            }
        }
    }
    return !rb->overread();
}

bool parse_long_term_rps(BitReader* rb, const HevcSps& sps, int cur_poc,
                         int cur_poc_lsb, HevcLtRps* rps) {
    rps->nb_refs = 0;
    if (!sps.long_term_ref_pics_present_flag) return true;
    const int max_poc_lsb = 1 << sps.log2_max_poc_lsb;
    int prev_delta_msb = 0;
    unsigned nb_sps = 0;
    if (sps.num_long_term_ref_pics_sps > 0) nb_sps = rb->ue();
    const unsigned nb_sh = rb->ue();
    if (nb_sps > static_cast<unsigned>(sps.num_long_term_ref_pics_sps))
        return false;
    if (nb_sh + nb_sps > 32) return false;
    rps->nb_refs = static_cast<int>(nb_sh + nb_sps);
    for (int i = 0; i < rps->nb_refs; ++i) {
        if (i < static_cast<int>(nb_sps)) {
            int lt_idx_sps = 0;
            if (sps.num_long_term_ref_pics_sps > 1)
                lt_idx_sps = static_cast<int>(rb->u(ceil_log2(
                    static_cast<unsigned>(sps.num_long_term_ref_pics_sps))));
            rps->poc[i] = sps.lt_ref_pic_poc_lsb_sps[lt_idx_sps];
            rps->used[i] = sps.used_by_curr_pic_lt_sps_flag[lt_idx_sps];
        } else {
            rps->poc[i] = static_cast<int>(rb->u(sps.log2_max_poc_lsb));
            rps->used[i] = static_cast<uint8_t>(rb->u1());
        }
        rps->poc_msb_present[i] = static_cast<uint8_t>(rb->u1());
        if (rps->poc_msb_present[i]) {
            int64_t delta = rb->ue();
            if (i && i != static_cast<int>(nb_sps)) delta += prev_delta_msb;
            const int64_t poc = static_cast<int64_t>(rps->poc[i]) + cur_poc -
                                delta * max_poc_lsb - cur_poc_lsb;
            if (poc != static_cast<int32_t>(poc)) return false;
            rps->poc[i] = static_cast<int>(poc);
            prev_delta_msb = static_cast<int>(delta);
        }
    }
    return !rb->overread();
}

int hevc_compute_poc(const HevcSps& sps, int poc_tid0, int poc_lsb,
                     int nal_unit_type) {
    const int max_poc_lsb = 1 << sps.log2_max_poc_lsb;
    const int prev_poc_lsb = poc_tid0 % max_poc_lsb;
    const int prev_poc_msb = poc_tid0 - prev_poc_lsb;
    int poc_msb;
    if (poc_lsb < prev_poc_lsb && prev_poc_lsb - poc_lsb >= max_poc_lsb / 2)
        poc_msb = prev_poc_msb + max_poc_lsb;
    else if (poc_lsb > prev_poc_lsb &&
             poc_lsb - prev_poc_lsb > max_poc_lsb / 2)
        poc_msb = prev_poc_msb - max_poc_lsb;
    else
        poc_msb = prev_poc_msb;
    if (nal_unit_type == HEVC_NAL_BLA_W_LP ||
        nal_unit_type == HEVC_NAL_BLA_W_RADL ||
        nal_unit_type == HEVC_NAL_BLA_N_LP)
        poc_msb = 0;
    return poc_msb + poc_lsb;
}

/* ---- VPS (validity only) ------------------------------------------ */

bool HevcParamSets::put_vps(BitReader* rb) {
    err_ = HevcPsError::None;
    const int vps_id = static_cast<int>(rb->u(4));
    if (rb->u(2) != 3) { /* vps_reserved_three_2bits */
        err_ = HevcPsError::Syntax;
        return false;
    }
    /* recorded: the PPS multilayer extension validates against it */
    vps_max_layers_[vps_id] = static_cast<int>(rb->u(6)) + 1;
    const int max_sub_layers = static_cast<int>(rb->u(3)) + 1;
    rb->u1(); /* temporal_id_nesting */
    if (rb->u(16) != 0xffff) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (max_sub_layers > kHevcMaxSubLayers) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    HevcPtl ptl;
    if (!decode_ptl(rb, &ptl, max_sub_layers)) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int start = rb->u1() ? 0 : max_sub_layers - 1;
    for (int i = start; i < max_sub_layers; ++i) {
        const uint32_t max_dec = rb->ue() + 1;
        rb->ue(); /* num_reorder_pics */
        rb->ue(); /* max_latency_increase_minus1 */
        if (max_dec > static_cast<unsigned>(kHevcMaxRefs) || !max_dec) {
            err_ = HevcPsError::Syntax;
            return false;
        }
    }
    const int max_layer_id = static_cast<int>(rb->u(6));
    const uint32_t num_layer_sets = rb->ue() + 1;
    if (num_layer_sets < 1 || num_layer_sets > 1024) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    for (unsigned i = 1; i < num_layer_sets; ++i)
        for (int j = 0; j <= max_layer_id; ++j) rb->u1();
    if (rb->u1()) { /* vps_timing_info_present */
        rb->u(32);  /* num_units_in_tick */
        rb->u(32);  /* time_scale */
        if (rb->u1()) rb->ue(); /* poc_proportional_to_timing */
        const uint32_t n_hrd = rb->ue();
        for (uint32_t i = 0; i < std::min(n_hrd, 1024u); ++i) {
            rb->ue(); /* hrd_layer_set_idx */
            const int common = i ? static_cast<int>(rb->u1()) : 1;
            if (!decode_hrd(rb, common, max_sub_layers)) {
                err_ = HevcPsError::Syntax;
                return false;
            }
        }
    }
    rb->u1(); /* vps_extension_flag */
    if (rb->overread()) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    vps_valid_[vps_id] = true;
    return true;
}


/* ---- SPS ----------------------------------------------------------- */

bool HevcParamSets::put_sps(BitReader* rb) {
    err_ = HevcPsError::None;
    last_sps_valid_ = false; /* a failed parse reports no last SPS */
    HevcSps sps{};
    sps.vps_id = static_cast<int>(rb->u(4));
    if (!vps_valid(sps.vps_id)) {
        err_ = HevcPsError::Syntax; /* FFmpeg: "VPS does not exist" */
        return false;
    }
    sps.max_sub_layers = static_cast<int>(rb->u(3)) + 1;
    if (sps.max_sub_layers > kHevcMaxSubLayers) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    sps.temporal_id_nesting_flag = static_cast<int>(rb->u1());
    if (!decode_ptl(rb, &sps.ptl, sps.max_sub_layers)) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int sps_id = static_cast<int>(rb->ue());
    if (sps_id >= kHevcMaxSpsCount) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    sps.chroma_format_idc = static_cast<int>(rb->ue());
    if (sps.chroma_format_idc > 3) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (sps.chroma_format_idc == 3)
        sps.separate_colour_plane_flag = static_cast<int>(rb->u1());
    if (sps.separate_colour_plane_flag) sps.chroma_format_idc = 0;
    sps.width = static_cast<int>(rb->ue());
    sps.height = static_cast<int>(rb->ue());
    if (sps.width <= 0 || sps.height <= 0 || sps.width >= (1 << 20) ||
        sps.height >= (1 << 20) ||
        (sps.width & 3) || (sps.height & 3)) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (rb->u1()) { /* conformance_window_flag */
        const int hm = sub_width_c(sps.chroma_format_idc);
        const int vm = sub_height_c(sps.chroma_format_idc);
        sps.pic_conf_win.left =
            rb->ue() * static_cast<unsigned>(hm);
        sps.pic_conf_win.right =
            rb->ue() * static_cast<unsigned>(hm);
        sps.pic_conf_win.top =
            rb->ue() * static_cast<unsigned>(vm);
        sps.pic_conf_win.bottom =
            rb->ue() * static_cast<unsigned>(vm);
        sps.output_window = sps.pic_conf_win;
    }
    sps.bit_depth = static_cast<int>(rb->ue()) + 8;
    if (sps.bit_depth > 16) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int bd_chroma = static_cast<int>(rb->ue()) + 8;
    if (bd_chroma > 16) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (sps.chroma_format_idc && bd_chroma != sps.bit_depth) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    sps.bit_depth_chroma = bd_chroma;
    sps.log2_max_poc_lsb = static_cast<int>(rb->ue()) + 4;
    if (sps.log2_max_poc_lsb > 16) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int start = rb->u1() ? 0 : sps.max_sub_layers - 1;
    for (int i = start; i < sps.max_sub_layers; ++i) {
        sps.max_dec_pic_buffering[i] = static_cast<int>(rb->ue() + 1);
        sps.num_reorder_pics[i] = static_cast<int>(rb->ue());
        rb->ue(); /* max_latency_increase_minus1 */
        if (sps.max_dec_pic_buffering[i] > kHevcMaxRefs) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        if (sps.num_reorder_pics[i] >
            sps.max_dec_pic_buffering[i] - 1) {
            /* FFmpeg warns (EXPLODE off) and derives the buffering
             * from the reorder window. */
            sps.max_dec_pic_buffering[i] = sps.num_reorder_pics[i] + 1;
        }
    }
    for (int i = 0; i < start; ++i) {
        sps.max_dec_pic_buffering[i] = sps.max_dec_pic_buffering[start];
        sps.num_reorder_pics[i] = sps.num_reorder_pics[start];
    }
    sps.log2_min_cb_size = static_cast<int>(rb->ue()) + 3;
    sps.log2_diff_max_min_coding_block_size = static_cast<int>(rb->ue());
    sps.log2_min_tb_size = static_cast<int>(rb->ue()) + 2;
    sps.log2_diff_max_min_transform_block_size =
        static_cast<int>(rb->ue());
    sps.log2_max_trafo_size =
        sps.log2_diff_max_min_transform_block_size + sps.log2_min_tb_size;
    if (sps.log2_min_cb_size < 3 || sps.log2_min_cb_size > 30 ||
        sps.log2_diff_max_min_coding_block_size > 30 ||
        sps.log2_min_tb_size >= sps.log2_min_cb_size ||
        sps.log2_min_tb_size < 2 ||
        sps.log2_diff_max_min_transform_block_size > 30) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    sps.max_transform_hierarchy_depth_inter = static_cast<int>(rb->ue());
    sps.max_transform_hierarchy_depth_intra = static_cast<int>(rb->ue());
    sps.scaling_list_enable_flag = static_cast<int>(rb->u1());
    if (sps.scaling_list_enable_flag) {
        sps.scaling_list.set_defaults();
        if (rb->u1() && !scaling_list_data(rb, &sps.scaling_list)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
    }
    sps.amp_enabled_flag = static_cast<int>(rb->u1());
    sps.sao_enabled = static_cast<int>(rb->u1());
    sps.pcm_enabled_flag = static_cast<int>(rb->u1());
    if (sps.pcm_enabled_flag) {
        sps.pcm_bit_depth = static_cast<int>(rb->u(4)) + 1;
        sps.pcm_bit_depth_chroma = static_cast<int>(rb->u(4)) + 1;
        sps.pcm_log2_min_cb_size = static_cast<int>(rb->ue()) + 3;
        sps.pcm_log2_diff_max_min = static_cast<int>(rb->ue());
        if (std::max(sps.pcm_bit_depth, sps.pcm_bit_depth_chroma) >
            sps.bit_depth) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        sps.pcm_loop_filter_disable_flag = static_cast<int>(rb->u1());
    }
    sps.nb_st_rps = static_cast<int>(rb->ue());
    if (sps.nb_st_rps > kHevcMaxStRps) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    for (int i = 0; i < sps.nb_st_rps; ++i)
        if (!parse_short_term_rps(rb, &sps.st_rps[i], sps, 0)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
    sps.long_term_ref_pics_present_flag = static_cast<int>(rb->u1());
    if (sps.long_term_ref_pics_present_flag) {
        sps.num_long_term_ref_pics_sps = static_cast<int>(rb->ue());
        if (sps.num_long_term_ref_pics_sps > kHevcMaxLtPics) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        for (int i = 0; i < sps.num_long_term_ref_pics_sps; ++i) {
            sps.lt_ref_pic_poc_lsb_sps[i] =
                static_cast<int>(rb->u(sps.log2_max_poc_lsb));
            sps.used_by_curr_pic_lt_sps_flag[i] =
                static_cast<uint8_t>(rb->u1());
        }
    }
    sps.sps_temporal_mvp_enabled_flag = static_cast<int>(rb->u1());
    sps.sps_strong_intra_smoothing_enable_flag =
        static_cast<int>(rb->u1());
    if (rb->u1()) { /* vui_present */
        HevcWindow def_disp;
        if (!parse_sps_vui(rb, &sps, &def_disp)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        sps.output_window.left += def_disp.left;
        sps.output_window.right += def_disp.right;
        sps.output_window.top += def_disp.top;
        sps.output_window.bottom += def_disp.bottom;
    }
    sps.sps_extension_present_flag = static_cast<int>(rb->u1());
    if (sps.sps_extension_present_flag) {
        sps.sps_range_extension_flag = static_cast<int>(rb->u1());
        sps.sps_multilayer_extension_flag = static_cast<int>(rb->u1());
        sps.sps_3d_extension_flag = static_cast<int>(rb->u1());
        sps.sps_scc_extension_flag = static_cast<int>(rb->u1());
        rb->u(4); /* sps_extension_4bits */
        if (sps.sps_range_extension_flag) {
            /* FFmpeg parses 9 flags here */
            for (int i = 0; i < 9; ++i) rb->u1(); /* shape only */
        }
        if (sps.sps_multilayer_extension_flag)
            rb->u1(); /* inter_view_mv_vert_constraint_flag */
        if (sps.sps_3d_extension_flag) {
            for (int i = 0; i <= 1; ++i) {
                rb->u1(); /* iv_di_mc_enabled_flag */
                rb->u1(); /* iv_mv_scal_enabled_flag */
                if (i == 0) {
                    rb->ue(); /* log2_ivmc_sub_pb_size_minus3 */
                    rb->u1(); /* iv_res_pred_enabled_flag */
                    rb->u1(); /* depth_ref_enabled_flag */
                    rb->u1(); /* vsp_mc_enabled_flag */
                    rb->u1(); /* dbbp_enabled_flag */
                } else {
                    rb->u1(); /* tex_mc_enabled_flag */
                    rb->ue(); /* log2_ivmc_sub_pb_size_minus3 */
                    rb->u1(); /* intra_contour_enabled_flag */
                    rb->u1(); /* intra_dc_only_wedge_enabled_flag */
                    rb->u1(); /* cqt_cu_part_pred_enabled_flag */
                    rb->u1(); /* inter_dc_only_enabled_flag */
                    rb->u1(); /* skip_intra_enabled_flag */
                }
            }
        }
        if (sps.sps_scc_extension_flag) {
            sps.sps_curr_pic_ref_enabled_flag =
                static_cast<int>(rb->u1());
            if (rb->u1()) { /* palette_mode_enabled */
                rb->ue();   /* palette_max_size */
                rb->ue();   /* delta_palette_max_predictor_size */
                if (rb->u1()) { /* initializers_present */
                    const int n = static_cast<int>(rb->ue() + 1);
                    if (n > 128) {
                        err_ = HevcPsError::Syntax;
                        return false;
                    }
                    const int comps = sps.chroma_format_idc ? 3 : 1;
                    for (int c = 0; c < comps; ++c) {
                        const int bits =
                            c ? sps.bit_depth_chroma : sps.bit_depth;
                        for (int k = 0; k < n; ++k) rb->u(bits);
                    }
                }
            }
            rb->u(2); /* motion_vector_resolution_control_idc */
            rb->u1(); /* intra_boundary_filtering_disabled */
        }
    }
    /* Out-of-range crop: FFmpeg warns and shows the whole surface. */
    if (static_cast<int>(sps.output_window.left) >=
            (1 << 30) - static_cast<int>(sps.output_window.right) ||
        static_cast<int>(sps.output_window.top) >=
            (1 << 30) - static_cast<int>(sps.output_window.bottom) ||
        static_cast<int>(sps.output_window.left) +
                static_cast<int>(sps.output_window.right) >=
            sps.width ||
        static_cast<int>(sps.output_window.top) +
                static_cast<int>(sps.output_window.bottom) >=
            sps.height) {
        sps.output_window = HevcWindow{};
        sps.pic_conf_win = HevcWindow{};
    }
    /* inferred parameters (FFmpeg tail) */
    sps.log2_ctb_size =
        sps.log2_min_cb_size + sps.log2_diff_max_min_coding_block_size;
    if (sps.log2_ctb_size > kHevcMaxLog2CtbSize || sps.log2_ctb_size < 4) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    sps.ctb_width =
        (sps.width + (1 << sps.log2_ctb_size) - 1) >> sps.log2_ctb_size;
    sps.ctb_height =
        (sps.height + (1 << sps.log2_ctb_size) - 1) >> sps.log2_ctb_size;
    sps.ctb_size = sps.ctb_width * sps.ctb_height;
    sps.qp_bd_offset = 6 * (sps.bit_depth - 8);
    if ((sps.width & ((1 << sps.log2_min_cb_size) - 1)) ||
        (sps.height & ((1 << sps.log2_min_cb_size) - 1))) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (sps.max_transform_hierarchy_depth_inter >
            sps.log2_ctb_size - sps.log2_min_tb_size ||
        sps.max_transform_hierarchy_depth_intra >
            sps.log2_ctb_size - sps.log2_min_tb_size ||
        sps.log2_max_trafo_size > std::min(sps.log2_ctb_size, 5)) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (rb->overread()) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    /* FFmpeg dedup: an identical re-sent SPS keeps the original (and
     * its dependent PPSes). */
    last_sps_id_ = sps_id;
    last_sps_valid_ = true;
    if (sps_valid_[sps_id] && sps_[sps_id].same_as(sps)) return true;
    remove_sps_dependent_pps(sps_id);
    sps_[sps_id] = sps;
    sps_valid_[sps_id] = true;
    return true;
}

/* ---- PPS ----------------------------------------------------------- */

bool HevcParamSets::put_pps(BitReader* rb) {
    err_ = HevcPsError::None;
    HevcPps pps{};
    pps.loop_filter_across_tiles_enabled_flag = 1;
    pps.num_tile_columns = 1;
    pps.num_tile_rows = 1;
    pps.uniform_spacing_flag = 1;

    const int pps_id = static_cast<int>(rb->ue());
    if (pps_id >= kHevcMaxPpsCount) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.pps_id = pps_id;
    pps.sps_id = static_cast<int>(rb->ue());
    if (pps.sps_id >= kHevcMaxSpsCount || !sps_valid_[pps.sps_id]) {
        err_ = HevcPsError::Syntax; /* FFmpeg: "SPS does not exist" */
        return false;
    }
    const HevcSps& sps = sps_[pps.sps_id];

    pps.dependent_slice_segments_enabled_flag =
        static_cast<int>(rb->u1());
    pps.output_flag_present_flag = static_cast<int>(rb->u1());
    pps.num_extra_slice_header_bits = static_cast<int>(rb->u(3));
    pps.sign_data_hiding_flag = static_cast<int>(rb->u1());
    pps.cabac_init_present_flag = static_cast<int>(rb->u1());
    pps.num_ref_idx_l0_default_active = static_cast<int>(rb->ue() + 1);
    pps.num_ref_idx_l1_default_active = static_cast<int>(rb->ue() + 1);
    if (pps.num_ref_idx_l0_default_active >= kHevcMaxRefs ||
        pps.num_ref_idx_l1_default_active >= kHevcMaxRefs) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.pic_init_qp_minus26 = rb->se();
    pps.constrained_intra_pred_flag = static_cast<int>(rb->u1());
    pps.transform_skip_enabled_flag = static_cast<int>(rb->u1());
    pps.cu_qp_delta_enabled_flag = static_cast<int>(rb->u1());
    if (pps.cu_qp_delta_enabled_flag)
        pps.diff_cu_qp_delta_depth = static_cast<int>(rb->ue());
    if (pps.diff_cu_qp_delta_depth < 0 ||
        pps.diff_cu_qp_delta_depth >
            sps.log2_diff_max_min_coding_block_size) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.cb_qp_offset = rb->se();
    if (pps.cb_qp_offset < -12 || pps.cb_qp_offset > 12) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.cr_qp_offset = rb->se();
    if (pps.cr_qp_offset < -12 || pps.cr_qp_offset > 12) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.pic_slice_level_chroma_qp_offsets_present_flag =
        static_cast<int>(rb->u1());
    pps.weighted_pred_flag = static_cast<int>(rb->u1());
    pps.weighted_bipred_flag = static_cast<int>(rb->u1());
    pps.transquant_bypass_enable_flag = static_cast<int>(rb->u1());
    pps.tiles_enabled_flag = static_cast<int>(rb->u1());
    pps.entropy_coding_sync_enabled_flag = static_cast<int>(rb->u1());
    if (pps.tiles_enabled_flag) {
        const int cols_minus1 = static_cast<int>(rb->ue());
        const int rows_minus1 = static_cast<int>(rb->ue());
        if (cols_minus1 < 0 || cols_minus1 >= sps.ctb_width ||
            rows_minus1 < 0 || rows_minus1 >= sps.ctb_height ||
            cols_minus1 + 1 > 20 || rows_minus1 + 1 > 22) {
            /* FFmpeg bounds against ctb dims; the fixed arrays cap the
             * rest (the VA buffers hold 19/21 entries) - wider tile
             * grids are a contract reject, the wrapper owns them. */
            err_ = cols_minus1 < 0 || rows_minus1 < 0
                       ? HevcPsError::Syntax
                       : HevcPsError::Contract;
            return false;
        }
        pps.num_tile_columns = cols_minus1 + 1;
        pps.num_tile_rows = rows_minus1 + 1;
        pps.uniform_spacing_flag = static_cast<int>(rb->u1());
        if (!pps.uniform_spacing_flag) {
            unsigned sum = 0;
            for (int i = 0; i < pps.num_tile_columns - 1; ++i) {
                pps.column_width[i] = static_cast<int>(rb->ue() + 1);
                sum += static_cast<unsigned>(pps.column_width[i]);
            }
            if (sum >= static_cast<unsigned>(sps.ctb_width)) {
                err_ = HevcPsError::Syntax;
                return false;
            }
            pps.column_width[pps.num_tile_columns - 1] =
                sps.ctb_width - static_cast<int>(sum);
            sum = 0;
            for (int i = 0; i < pps.num_tile_rows - 1; ++i) {
                pps.row_height[i] = static_cast<int>(rb->ue() + 1);
                sum += static_cast<unsigned>(pps.row_height[i]);
            }
            if (sum >= static_cast<unsigned>(sps.ctb_height)) {
                err_ = HevcPsError::Syntax;
                return false;
            }
            pps.row_height[pps.num_tile_rows - 1] =
                sps.ctb_height - static_cast<int>(sum);
        }
        pps.loop_filter_across_tiles_enabled_flag =
            static_cast<int>(rb->u1());
    }
    pps.seq_loop_filter_across_slices_enabled_flag =
        static_cast<int>(rb->u1());
    pps.deblocking_filter_control_present_flag =
        static_cast<int>(rb->u1());
    if (pps.deblocking_filter_control_present_flag) {
        pps.deblocking_filter_override_enabled_flag =
            static_cast<int>(rb->u1());
        pps.disable_dbf = static_cast<int>(rb->u1());
        if (!pps.disable_dbf) {
            const int beta = rb->se();
            const int tc = rb->se();
            if (beta < -6 || beta > 6 || tc < -6 || tc > 6) {
                err_ = HevcPsError::Syntax;
                return false;
            }
            pps.beta_offset = 2 * beta;
            pps.tc_offset = 2 * tc;
        }
    }
    pps.scaling_list_data_present_flag = static_cast<int>(rb->u1());
    if (pps.scaling_list_data_present_flag) {
        pps.scaling_list.set_defaults();
        if (!scaling_list_data(rb, &pps.scaling_list)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
    }
    pps.lists_modification_present_flag = static_cast<int>(rb->u1());
    const int log2_pml_minus2 = static_cast<int>(rb->ue());
    if (log2_pml_minus2 > sps.log2_ctb_size) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.log2_parallel_merge_level = log2_pml_minus2 + 2;
    pps.slice_header_extension_present_flag =
        static_cast<int>(rb->u1());
    pps.pps_extension_present_flag = static_cast<int>(rb->u1());
    if (pps.pps_extension_present_flag) {
        pps.pps_range_extensions_flag = static_cast<int>(rb->u1());
        pps.pps_multilayer_extension_flag = static_cast<int>(rb->u1());
        pps.pps_3d_extension_flag = static_cast<int>(rb->u1());
        pps.pps_scc_extension_flag = static_cast<int>(rb->u1());
        rb->u(4); /* pps_extension_4bits */
        if (sps.ptl.profile_idc >= 4 && pps.pps_range_extensions_flag) {
            if (!parse_pps_range_extensions(rb, &pps, sps)) {
                err_ = HevcPsError::Syntax;
                return false;
            }
        }
        if (pps.pps_multilayer_extension_flag &&
            !parse_pps_multilayer_extension(rb, &pps, sps, this)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        if (pps.pps_3d_extension_flag &&
            !parse_pps_3d_extension(rb, &pps)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        if (pps.pps_scc_extension_flag &&
            !parse_pps_scc_extension(rb, &pps, sps)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
    }
    /* inferred: uniform tile spacing (FFmpeg setup_pps head) */
    if (pps.uniform_spacing_flag) {
        for (int i = 0; i < pps.num_tile_columns; ++i)
            pps.column_width[i] =
                ((i + 1) * sps.ctb_width) / pps.num_tile_columns -
                (i * sps.ctb_width) / pps.num_tile_columns;
        for (int i = 0; i < pps.num_tile_rows; ++i)
            pps.row_height[i] =
                ((i + 1) * sps.ctb_height) / pps.num_tile_rows -
                (i * sps.ctb_height) / pps.num_tile_rows;
    }
    if (rb->bits_left() < 0) {
        /* FFmpeg: warn + keep (the SPS tail rejects, the PPS tail does
         * not - ff_hevc_decode_nal_pps logs "Overread PPS by N bits"
         * and lands the PPS). A truncated extension block leaves the
         * prefix (slice-header-relevant fields) intact, so slice
         * parsing stays in sync; PS_A_VIDYO_3 rides exactly this
         * shape and the wrapper decodes it. */
        ULOG_WARN("parse: PPS overread by %d bits, kept", -rb->bits_left());
    }
    pps_[pps_id] = pps;
    pps_valid_[pps_id] = true;
    return true;
}

} // namespace parse
} // namespace ucodec
