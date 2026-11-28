// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC parameter set parsing from ITU-T Rec. H.265.
 * See hevc_ps.h for the clause map. */
#include "hevc_ps.h"

#include "../common/uc_log.h"

#include <algorithm>
#include <array>

namespace ucodec {
namespace parse {

namespace {

/* Default scaling matrices used when scaling_list_enabled_flag is set
 * but no explicit data follows (7.4.3.2.1). The 4x4 matrix is flat 16;
 * the 8x8 rows below are replicated upward by the driver through the
 * VA IQ-matrix contract. */
constexpr uint8_t kDefaultScalingIntra[64] = {
    16, 16, 16, 16, 17, 18, 21, 24, 16, 16, 16, 16, 17, 19, 22, 25,
    16, 16, 17, 18, 20, 22, 25, 29, 16, 16, 18, 21, 24, 27, 31, 36,
    17, 17, 20, 24, 30, 35, 41, 47, 18, 19, 22, 27, 35, 44, 54, 65,
    21, 22, 25, 31, 41, 54, 70, 88, 24, 25, 29, 36, 47, 65, 88, 115};
constexpr uint8_t kDefaultScalingInter[64] = {
    16, 16, 16, 16, 17, 18, 20, 24, 16, 16, 16, 17, 18, 20, 24, 25,
    16, 16, 17, 18, 20, 24, 25, 28, 16, 17, 18, 20, 24, 25, 28, 33,
    17, 18, 20, 24, 25, 28, 33, 41, 18, 20, 24, 25, 28, 33, 41, 54,
    20, 24, 25, 28, 33, 41, 54, 71, 24, 25, 28, 33, 41, 54, 71, 91};

/* Up-right diagonal scan order used by scaling_list_data (7.3.4):
 * diagonals from the top-left corner, x increasing inside a diagonal.
 * Generated from the geometry (positions are raster indices). */
template <int N>
constexpr std::array<uint8_t, N * N> make_diagonal_scan() {
    std::array<uint8_t, N * N> scan{};
    int index = 0;
    for (int diagonal = 0; diagonal <= 2 * (N - 1); ++diagonal) {
        const int first_x = diagonal > N - 1 ? diagonal - (N - 1) : 0;
        const int last_x = diagonal < N ? diagonal : N - 1;
        for (int x = first_x; x <= last_x; ++x) {
            const int y = diagonal - x;
            scan[index++] = static_cast<uint8_t>(y * N + x);
        }
    }
    return scan;
}

constexpr auto kDiagScan4x4 = make_diagonal_scan<4>();
constexpr auto kDiagScan8x8 = make_diagonal_scan<8>();

/* Chroma sub-sampling factors of Table 6-1. */
int chroma_sub_width(int chroma_format_idc) {
    static constexpr int kSubWidth[4] = {1, 2, 2, 1};
    return kSubWidth[chroma_format_idc & 3];
}

int chroma_sub_height(int chroma_format_idc) {
    static constexpr int kSubHeight[4] = {1, 2, 1, 1};
    return kSubHeight[chroma_format_idc & 3];
}

/* ceil(log2(v)) for v >= 1. */
int ceil_log2(unsigned value) {
    int bits = 0;
    while ((1u << bits) < value) ++bits;
    return bits;
}

} // namespace

void HevcScalingList::set_defaults() {
    for (int matrix = 0; matrix < 6; ++matrix) {
        std::memset(sl[0][matrix], 16, 16);
        sl_dc[0][matrix] = 16;
        sl_dc[1][matrix] = 16;
        const uint8_t* row =
            matrix < 3 ? kDefaultScalingIntra : kDefaultScalingInter;
        std::memcpy(sl[1][matrix], row, 64);
        std::memcpy(sl[2][matrix], row, 64);
        std::memcpy(sl[3][matrix], row, 64);
    }
}

namespace {

/* 7.3.3 profile_tier_level: the general PTL fields. The reserved-bit
 * lengths depend on the profile idc and its compatibility flags. */
bool parse_profile_tier_level(BitReader* rb, HevcPtl* ptl) {
    ptl->profile_space = static_cast<int>(rb->u(2));
    ptl->tier_flag = static_cast<int>(rb->u1());
    ptl->profile_idc = static_cast<int>(rb->u(5));

    uint8_t compatibility[32];
    for (int i = 0; i < 32; ++i)
        compatibility[i] = static_cast<uint8_t>(rb->u1());
    if (ptl->profile_idc == 0) {
        /* Profile 0 means "no profile": the first compatibility flag
         * that is set names the actual profile. */
        for (int i = 1; i < 32; ++i) {
            if (compatibility[i]) {
                ptl->profile_idc = i;
                break;
            }
        }
    }
    ptl->progressive_source_flag = static_cast<int>(rb->u1());
    ptl->interlaced_source_flag = static_cast<int>(rb->u1());
    rb->u1(); /* general_non_packed_constraint_flag */
    rb->u1(); /* general_frame_only_constraint_flag */

    const auto matches = [&](int idc) {
        return ptl->profile_idc == idc || compatibility[idc];
    };
    if (matches(4) || matches(5) || matches(6) || matches(7) ||
        matches(8) || matches(9) || matches(10)) {
        rb->u1(); /* general_max_12bit_constraint_flag */
        rb->u1(); /* general_max_10bit_constraint_flag */
        rb->u1(); /* general_max_8bit_constraint_flag */
        rb->u1(); /* general_max_422chroma_constraint_flag */
        rb->u1(); /* general_max_420chroma_constraint_flag */
        rb->u1(); /* general_max_monochrome_constraint_flag */
        rb->u1(); /* general_intra_constraint_flag */
        rb->u1(); /* general_one_picture_only_constraint_flag */
        rb->u1(); /* general_lower_bit_rate_constraint_flag */
        if (matches(5) || matches(9) || matches(10)) {
            rb->u1(); /* general_max_14bit_constraint_flag */
            rb->u(33); /* general_reserved_zero_33bits */
        } else {
            rb->u(34); /* general_reserved_zero_34bits */
        }
    } else if (matches(2)) {
        rb->u(7); /* general_reserved_zero_7bits */
        rb->u1(); /* general_one_picture_only_constraint_flag */
        rb->u(35); /* general_reserved_zero_35bits */
    } else {
        rb->u(43); /* general_reserved_zero_43bits */
    }
    if (matches(1) || matches(2) || matches(3) || matches(4) ||
        matches(5) || matches(9)) {
        rb->u1(); /* general_inbld_flag */
    } else {
        rb->u1(); /* general_reserved_zero_bit */
    }
    return !rb->overread();
}

/* 7.3.3: general PTL + level + the per-sub-layer continuation. */
bool parse_ptl(BitReader* rb, HevcPtl* ptl, int max_sub_layers) {
    if (!parse_profile_tier_level(rb, ptl) || rb->overread()) return false;
    /* Room for the level and at least one presence-flag pair. */
    if (rb->bits_left() < 8 + 16 * static_cast<int>(max_sub_layers - 1 > 0))
        return false;
    ptl->level_idc = static_cast<int>(rb->u(8));
    if (max_sub_layers <= 1) return true;

    uint8_t profile_present[kHevcMaxSubLayers] = {};
    uint8_t level_present[kHevcMaxSubLayers] = {};
    for (int i = 0; i < max_sub_layers - 1; ++i) {
        profile_present[i] = static_cast<uint8_t>(rb->u1());
        level_present[i] = static_cast<uint8_t>(rb->u1());
    }
    /* The remaining presence-flag slots are reserved_zero_2bits. */
    for (int i = max_sub_layers - 1; i < 8; ++i) rb->u(2);
    for (int i = 0; i < max_sub_layers - 1; ++i) {
        if (profile_present[i] && !parse_profile_tier_level(rb, ptl))
            return false;
        if (level_present[i]) rb->u(8);
    }
    return !rb->overread();
}

/* E.2.3 hrd_parameters: skipped bit-exactly (no host state). */
bool skip_hrd_parameters(BitReader* rb, int common_info_present,
                         int max_sub_layers) {
    int nal_present = 0;
    int vcl_present = 0;
    int sub_pic = 0;
    if (common_info_present) {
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
    for (int layer = 0; layer < max_sub_layers; ++layer) {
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
        const int cpb_count = static_cast<int>(cpb_cnt_minus1) + 1;
        for (int which = 0; which < 2; ++which) {
            if ((which ? vcl_present : nal_present) == 0) continue;
            for (int cpb = 0; cpb < cpb_count; ++cpb) {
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

/* 7.3.4 scaling_list_data. */
bool parse_scaling_list_data(BitReader* rb, HevcScalingList* list) {
    for (int size_id = 0; size_id < 4; ++size_id) {
        for (int matrix_id = 0; matrix_id < 6;
             matrix_id += (size_id == 3) ? 3 : 1) {
            const int pred_mode = static_cast<int>(rb->u1());
            if (!pred_mode) {
                /* Prediction from an earlier matrix. sizeId 3 steps
                 * three matrices at a time (7.3.4). */
                const uint32_t delta = rb->ue();
                if (delta) {
                    const int step = static_cast<int>(
                        delta * static_cast<unsigned>((size_id == 3) ? 3 : 1));
                    if (matrix_id < static_cast<int>(delta)) return false;
                    std::memcpy(list->sl[size_id][matrix_id],
                                list->sl[size_id][matrix_id - step],
                                size_id > 0 ? 64u : 16u);
                    if (size_id > 1) {
                        list->sl_dc[size_id - 2][matrix_id] =
                            list->sl_dc[size_id - 2][matrix_id - step];
                    }
                }
            } else {
                int next_coef = 8;
                const int coef_count =
                    std::min(64, 1 << (4 + (size_id << 1)));
                if (size_id > 1) {
                    const int dc_minus8 = rb->se();
                    if (dc_minus8 < -7 || dc_minus8 > 247) return false;
                    next_coef = dc_minus8 + 8;
                    list->sl_dc[size_id - 2][matrix_id] =
                        static_cast<uint8_t>(next_coef);
                }
                const uint8_t* scan = size_id == 0 ? kDiagScan4x4.data()
                                                   : kDiagScan8x8.data();
                for (int i = 0; i < coef_count; ++i) {
                    const int delta = rb->se();
                    next_coef = static_cast<int>(
                        (next_coef + 256u + static_cast<unsigned>(delta)) %
                        256u);
                    list->sl[size_id][matrix_id][scan[i]] =
                        static_cast<uint8_t>(next_coef);
                }
            }
        }
    }
    return !rb->overread();
}

/* E.2.3 VUI: the common parameters shared by H.264/HEVC. */
void parse_vui_common(BitReader* rb, HevcSps* sps) {
    if (rb->u1()) { /* aspect_ratio_info_present_flag */
        if (rb->u(8) == 255) { /* Extended_SAR */
            rb->u(16);
            rb->u(16);
        }
    }
    if (rb->u1()) rb->u1(); /* overscan_appropriate_flag */
    if (rb->u1()) {         /* video_signal_type_present_flag */
        sps->video_signal_type_present = 1;
        sps->video_format = static_cast<int>(rb->u(3));
        sps->video_full_range_flag = static_cast<int>(rb->u1());
        if (rb->u1()) { /* colour_description_present_flag */
            sps->colour_description_present = 1;
            sps->colour_primaries = static_cast<int>(rb->u(8));
            sps->transfer_characteristics = static_cast<int>(rb->u(8));
            sps->matrix_coefficients = static_cast<int>(rb->u(8));
        }
    }
    if (rb->u1()) { /* chroma_loc_info_present_flag */
        rb->ue();   /* chroma_sample_loc_type_top_field */
        rb->ue();   /* chroma_sample_loc_type_bottom_field */
    }
}

/* E.2.3 VUI: the SPS tail (timing/HRD/restriction) plus the default
 * display window. */
bool parse_vui(BitReader* rb, HevcSps* sps, HevcWindow* default_display) {
    parse_vui_common(rb, sps);
    rb->u1(); /* neutral_chroma_indication_flag */
    rb->u1(); /* field_seq_flag */
    rb->u1(); /* frame_field_info_present_flag */

    /* A known encoder shape omits the flag while the remaining VUI
     * bits still look like the following syntax element; treat that
     * bit pattern as "no default display window". */
    const bool default_display_flag =
        (rb->bits_left() >= 68 && rb->peek(21) == 0x100000)
            ? false
            : rb->u1() != 0;
    if (default_display_flag) {
        const int sub_width = chroma_sub_width(sps->chroma_format_idc);
        const int sub_height = chroma_sub_height(sps->chroma_format_idc);
        default_display->left = rb->ue() * static_cast<unsigned>(sub_width);
        default_display->right = rb->ue() * static_cast<unsigned>(sub_width);
        default_display->top = rb->ue() * static_cast<unsigned>(sub_height);
        default_display->bottom =
            rb->ue() * static_cast<unsigned>(sub_height);
    }
    if (rb->u1()) { /* vui_timing_info_present_flag */
        rb->u(32);  /* num_units_in_tick */
        rb->u(32);  /* time_scale */
        if (rb->u1()) rb->ue(); /* poc_proportional_to_timing_flag */
        if (rb->u1() &&         /* hrd_parameters_present_flag */
            !skip_hrd_parameters(rb, 1, sps->max_sub_layers))
            return false;
    }
    if (rb->u1()) { /* bitstream_restriction_flag */
        rb->u1();   /* tiles_fixed_structure_flag */
        rb->u1();   /* motion_vectors_over_pic_boundaries_flag */
        rb->u1();   /* restricted_ref_pic_lists_flag */
        rb->ue();   /* min_spatial_segmentation_idc */
        rb->ue();   /* max_bytes_per_pic_denom */
        rb->ue();   /* max_bits_per_min_cu_denom */
        rb->ue();   /* log2_max_mv_length_horizontal */
        rb->ue();   /* log2_max_mv_length_vertical */
    }
    return !rb->overread();
}

/* 7.3.2.3.1 PPS range extension (parsed for bit positioning; the VA
 * contract carries no rext buffers). */
bool parse_pps_range_extension(BitReader* rb, HevcPps* pps,
                               const HevcSps& sps) {
    if (pps->transform_skip_enabled_flag) rb->ue();
    rb->u1(); /* cross_component_prediction_enabled_flag */
    if (rb->u1()) { /* chroma_qp_offset_list_enabled_flag */
        rb->ue(); /* diff_cu_chroma_qp_offset_depth */
        if (rb->overread()) return true; /* truncated: keep the PPS */
        const unsigned list_len_minus1 = rb->ue();
        if (list_len_minus1 > 5) return false;
        for (unsigned i = 0; i <= list_len_minus1; ++i) {
            rb->se(); /* cb_qp_offset_list[i] */
            rb->se(); /* cr_qp_offset_list[i] */
        }
    }
    const unsigned sao_luma = rb->ue();
    const unsigned sao_chroma = rb->ue();
    if (rb->overread()) return true; /* truncated: keep the PPS */
    if (sao_luma > static_cast<unsigned>(std::max(sps.bit_depth - 10, 0)) ||
        sao_chroma >
            static_cast<unsigned>(std::max(sps.bit_depth_chroma - 10, 0)))
        return false;
    return true;
}

/* 7.3.2.3.2 colour_mapping_octants: a recursive position-only table. */
void parse_colour_mapping_octants(BitReader* rb, HevcPps* pps,
                                  int input_depth, int idx_y, int idx_cb,
                                  int idx_cr, int input_length) {
    const int parts_y = 1 << pps->cm_y_part_num_log2;
    const int split =
        input_depth < pps->cm_octant_depth ? static_cast<int>(rb->u1()) : 0;
    if (split) {
        for (int k = 0; k < 2; ++k) {
            for (int m = 0; m < 2; ++m) {
                for (int n = 0; n < 2; ++n) {
                    parse_colour_mapping_octants(
                        rb, pps, input_depth + 1,
                        idx_y + parts_y * k * input_length / 2,
                        idx_cb + m * input_length / 2,
                        idx_cr + n * input_length / 2, input_length / 2);
                }
            }
        }
        return;
    }
    for (int i = 0; i < parts_y; ++i) {
        for (int j = 0; j < 4; ++j) {
            if (!rb->u1()) continue; /* coded_res_flag */
            for (int component = 0; component < 3; ++component) {
                const unsigned res_coeff_q = rb->ue();
                const int res_bits =
                    std::max(0, 10 + pps->luma_bit_depth_cm_input -
                                    pps->luma_bit_depth_cm_output -
                                    pps->cm_res_quant_bits -
                                    pps->cm_delta_flc_bits);
                const unsigned res_coeff_r =
                    res_bits ? rb->u(res_bits) : 0;
                if (res_coeff_q || res_coeff_r) rb->u1();
            }
        }
    }
}

/* 7.3.2.3.3 PPS multilayer extension. A truncated payload keeps the
 * PPS: the prefix fields that slice parsing relies on are already
 * stored, and the stream stays in sync. */
bool parse_pps_multilayer_extension(BitReader* rb, HevcPps* pps,
                                    const HevcSps& sps,
                                    const HevcParamSets* ps) {
    pps->poc_reset_info_present_flag = static_cast<int>(rb->u1());
    pps->pps_infer_scaling_list_flag = static_cast<int>(rb->u1());
    if (pps->pps_infer_scaling_list_flag) rb->u(6); /* ref_layer_id */
    const unsigned ref_loc_count = rb->ue();
    if (rb->overread()) return true; /* truncated: keep the PPS */
    if (ref_loc_count >
        static_cast<unsigned>(ps->vps_max_layers(sps.vps_id) - 1))
        return false;
    pps->num_ref_loc_offsets = static_cast<int>(ref_loc_count);
    for (unsigned i = 0; i < ref_loc_count; ++i) {
        rb->u(6); /* ref_loc_offset_layer_id */
        if (rb->u1()) { /* scaled_ref_layer_offset_present_flag */
            rb->se();
            rb->se();
            rb->se();
            rb->se();
        }
        if (rb->u1()) { /* ref_region_offset_present_flag */
            rb->se();
            rb->se();
            rb->se();
            rb->se();
        }
        if (rb->u1()) { /* resample_phase_set_present_flag */
            rb->ue();
            rb->ue();
            rb->ue();
            rb->ue();
        }
    }
    pps->colour_mapping_enabled_flag = static_cast<int>(rb->u1());
    if (pps->colour_mapping_enabled_flag) {
        /* 7.3.2.3.4 colour_mapping_table */
        const unsigned ref_layers = rb->ue() + 1;
        if (rb->overread()) return true; /* truncated: keep the PPS */
        if (ref_layers > 62) return false;
        for (unsigned i = 0; i < ref_layers; ++i) rb->u(6);
        pps->cm_octant_depth = static_cast<int>(rb->u(2));
        pps->cm_y_part_num_log2 = static_cast<int>(rb->u(2));
        pps->luma_bit_depth_cm_input = static_cast<int>(rb->ue()) + 8;
        rb->ue(); /* chroma_bit_depth_cm_input_minus8 */
        pps->luma_bit_depth_cm_output = static_cast<int>(rb->ue()) + 8;
        rb->ue(); /* chroma_bit_depth_cm_output_minus8 */
        pps->cm_res_quant_bits = static_cast<int>(rb->u(2));
        pps->cm_delta_flc_bits = static_cast<int>(rb->u(2)) + 1;
        if (pps->cm_octant_depth == 1) {
            rb->se(); /* cm_adapt_threshold_u_delta */
            rb->se(); /* cm_adapt_threshold_v_delta */
        }
        parse_colour_mapping_octants(rb, pps, 0, 0, 0, 0,
                                     1 << pps->cm_octant_depth);
    }
    return true;
}

/* 7.3.2.3.5 PPS 3D extension: the depth lookup table shape
 * (position-only). */
bool parse_pps_3d_extension(BitReader* rb, HevcPps* pps) {
    pps->pps_3d_dlts_present_flag = static_cast<int>(rb->u1());
    if (!pps->pps_3d_dlts_present_flag || rb->overread()) return true;
    pps->pps_depth_layers_minus1 = static_cast<int>(rb->u(6));
    const int depth_bits = static_cast<int>(rb->u(4)) + 8;
    for (int layer = 0; layer <= pps->pps_depth_layers_minus1 &&
                        !rb->overread();
         ++layer) {
        if (!rb->u1()) continue; /* dlt_flag[layer] */
        if (rb->u1()) continue;  /* dlt_pred_flag[layer] */
        if (rb->u1()) {          /* dlt_val_flags_present_flag[layer] */
            for (int i = 0; i < (1 << depth_bits) && !rb->overread(); ++i)
                rb->u1();
        } else {
            /* 7.3.2.3.6 delta_dlt */
            const unsigned num_values = rb->u(depth_bits);
            unsigned max_diff = 0;
            int length = 1;
            int min_diff_minus1 = -1;
            if (rb->overread()) return true;
            if (num_values > 1) max_diff = rb->u(depth_bits);
            if (num_values > 2 && max_diff) {
                length = 32 - __builtin_clz(max_diff);
                min_diff_minus1 = static_cast<int>(rb->u(length));
            }
            if (max_diff > static_cast<unsigned>(min_diff_minus1 + 1)) {
                length = 32 - __builtin_clz(
                                  max_diff -
                                  static_cast<unsigned>(min_diff_minus1 + 1));
                for (unsigned k = 1; k < num_values && !rb->overread(); ++k)
                    rb->u(length);
            }
        }
    }
    return true;
}

/* 7.3.2.3.7 PPS SCC extension. */
bool parse_pps_scc_extension(BitReader* rb, HevcPps* pps,
                             const HevcSps& sps) {
    pps->pps_curr_pic_ref_enabled_flag = static_cast<int>(rb->u1());
    if (rb->u1()) { /* residual_adaptive_colour_transform_enabled_flag */
        pps->pps_slice_act_qp_offsets_present_flag =
            static_cast<int>(rb->u1());
        const int act_y = rb->se() - 5;
        const int act_cb = rb->se() - 5;
        const int act_cr = rb->se() - 3;
        if (rb->overread()) return true; /* truncated: keep the PPS */
        if (act_y <= -12 || act_y >= 12 || act_cb <= -12 ||
            act_cb >= 12 || act_cr <= -12 || act_cr >= 12)
            return false;
    }
    if (rb->u1()) { /* pps_palette_predictor_initializers_present_flag */
        const unsigned count = rb->ue();
        if (rb->overread()) return true; /* truncated: keep the PPS */
        if (count > 0) {
            if (count > 128) return false;
            pps->pps_num_palette_predictor_initializers =
                static_cast<int>(count);
            const int monochrome = static_cast<int>(rb->u1());
            const int luma_depth = static_cast<int>(rb->ue()) + 8;
            if (luma_depth != sps.bit_depth) return false;
            int chroma_depth = 0;
            if (!monochrome) {
                chroma_depth = static_cast<int>(rb->ue()) + 8;
                if (chroma_depth != sps.bit_depth_chroma) return false;
            }
            const int components = monochrome ? 1 : 3;
            for (int component = 0; component < components; ++component) {
                for (unsigned i = 0; i < count; ++i)
                    rb->u(component ? chroma_depth : luma_depth);
            }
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
    int sps_index = -1;
    if (!is_slice_header) {
        for (int i = 0; i < sps.nb_st_rps; ++i) {
            if (&sps.st_rps[i] == rps) {
                sps_index = i;
                break;
            }
        }
    }
    /* The prediction flag exists when the set is not the SPS's first
     * one and the SPS carries at least one set (7.3.2.2.1). */
    const bool may_predict =
        is_slice_header ? sps.nb_st_rps > 0
                        : (sps_index > 0 && sps.nb_st_rps > 0);
    rps->rps_predict = may_predict ? static_cast<int>(rb->u1()) : 0;

    if (rps->rps_predict) {
        const HevcStRps* reference;
        if (is_slice_header) {
            rps->delta_idx = rb->ue() + 1;
            if (rps->delta_idx > static_cast<unsigned>(sps.nb_st_rps))
                return false;
            reference = &sps.st_rps[sps.nb_st_rps - rps->delta_idx];
            rps->rps_idx_num_delta_pocs = reference->num_delta_pocs;
        } else {
            if (sps_index <= 0) return false;
            reference = &sps.st_rps[sps_index - 1];
        }
        rps->delta_rps_sign = static_cast<int>(rb->u1());
        rps->abs_delta_rps = rb->ue() + 1;
        if (rps->abs_delta_rps > 32768) return false;
        const int delta_rps =
            (1 - (rps->delta_rps_sign << 1)) *
            static_cast<int>(rps->abs_delta_rps);

        int negative_count = 0;
        int count = 0;
        for (int i = 0; i <= reference->num_delta_pocs; ++i) {
            const int used = static_cast<int>(rb->u1());
            int use_delta = 0;
            if (!used) use_delta = static_cast<int>(rb->u1());
            if (!(used || use_delta)) continue;
            if (count >= 32) return false;
            rps->delta_poc[count] =
                i < reference->num_delta_pocs
                    ? delta_rps + reference->delta_poc[i]
                    : delta_rps;
            rps->used[count] = static_cast<uint8_t>(used);
            if (rps->delta_poc[count] < 0) ++negative_count;
            ++count;
        }
        rps->num_delta_pocs = count;
        rps->num_negative_pics = negative_count;
        /* Sort by POC delta, then reverse the negative prefix so the
         * closest past picture comes first (7.3.2.2.1). */
        for (int i = 1; i < rps->num_delta_pocs; ++i) {
            const int32_t delta = rps->delta_poc[i];
            const uint8_t used = rps->used[i];
            int j = i - 1;
            while (j >= 0 && delta < rps->delta_poc[j]) {
                rps->delta_poc[j + 1] = rps->delta_poc[j];
                rps->used[j + 1] = rps->used[j];
                --j;
            }
            rps->delta_poc[j + 1] = delta;
            rps->used[j + 1] = used;
        }
        for (int i = 0; i < (rps->num_negative_pics >> 1); ++i) {
            const int j = rps->num_negative_pics - 1 - i;
            std::swap(rps->delta_poc[i], rps->delta_poc[j]);
            std::swap(rps->used[i], rps->used[j]);
        }
    } else {
        rps->num_negative_pics = static_cast<int>(rb->ue());
        const int positive_count = static_cast<int>(rb->ue());
        if (rps->num_negative_pics >= kHevcMaxRefs ||
            positive_count >= kHevcMaxRefs)
            return false;
        rps->num_delta_pocs = rps->num_negative_pics + positive_count;
        if (rps->num_delta_pocs) {
            uint32_t previous = 0;
            for (int i = 0; i < rps->num_negative_pics; ++i) {
                const uint32_t delta = rb->ue() + 1;
                if (delta < 1 || delta > 32768) return false;
                previous -= delta;
                rps->delta_poc[i] = static_cast<int32_t>(previous);
                rps->used[i] = static_cast<uint8_t>(rb->u1());
            }
            previous = 0;
            for (int i = 0; i < positive_count; ++i) {
                const uint32_t delta = rb->ue() + 1;
                if (delta < 1 || delta > 32768) return false;
                previous += delta;
                rps->delta_poc[rps->num_negative_pics + i] =
                    static_cast<int32_t>(previous);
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
    int previous_delta_msb = 0;
    unsigned sps_count = 0;
    if (sps.num_long_term_ref_pics_sps > 0) sps_count = rb->ue();
    const unsigned slice_count = rb->ue();
    if (sps_count > static_cast<unsigned>(sps.num_long_term_ref_pics_sps))
        return false;
    if (slice_count + sps_count > 32) return false;
    rps->nb_refs = static_cast<int>(slice_count + sps_count);
    for (int i = 0; i < rps->nb_refs; ++i) {
        if (i < static_cast<int>(sps_count)) {
            int sps_index = 0;
            if (sps.num_long_term_ref_pics_sps > 1) {
                sps_index = static_cast<int>(rb->u(ceil_log2(
                    static_cast<unsigned>(sps.num_long_term_ref_pics_sps))));
            }
            rps->poc[i] = sps.lt_ref_pic_poc_lsb_sps[sps_index];
            rps->used[i] = sps.used_by_curr_pic_lt_sps_flag[sps_index];
        } else {
            rps->poc[i] = static_cast<int>(rb->u(sps.log2_max_poc_lsb));
            rps->used[i] = static_cast<uint8_t>(rb->u1());
        }
        rps->poc_msb_present[i] = static_cast<uint8_t>(rb->u1());
        if (!rps->poc_msb_present[i]) continue;
        int64_t delta = rb->ue();
        if (i && i != static_cast<int>(sps_count))
            delta += previous_delta_msb;
        const int64_t poc = static_cast<int64_t>(rps->poc[i]) + cur_poc -
                            delta * max_poc_lsb - cur_poc_lsb;
        if (poc != static_cast<int32_t>(poc)) return false;
        rps->poc[i] = static_cast<int>(poc);
        previous_delta_msb = static_cast<int>(delta);
    }
    return !rb->overread();
}

int hevc_compute_poc(const HevcSps& sps, int poc_tid0, int poc_lsb,
                     int nal_unit_type) {
    const int max_poc_lsb = 1 << sps.log2_max_poc_lsb;
    const int previous_lsb = poc_tid0 % max_poc_lsb;
    const int previous_msb = poc_tid0 - previous_lsb;
    int poc_msb;
    if (poc_lsb < previous_lsb &&
        previous_lsb - poc_lsb >= max_poc_lsb / 2)
        poc_msb = previous_msb + max_poc_lsb;
    else if (poc_lsb > previous_lsb &&
             poc_lsb - previous_lsb > max_poc_lsb / 2)
        poc_msb = previous_msb - max_poc_lsb;
    else
        poc_msb = previous_msb;
    /* BLA pictures restart the POC at zero (8.3.1). */
    if (nal_unit_type == HEVC_NAL_BLA_W_LP ||
        nal_unit_type == HEVC_NAL_BLA_W_RADL ||
        nal_unit_type == HEVC_NAL_BLA_N_LP)
        poc_msb = 0;
    return poc_msb + poc_lsb;
}

/* ---- VPS (validity + layer count) -------------------------------- */

bool HevcParamSets::put_vps(BitReader* rb) {
    err_ = HevcPsError::None;
    const int vps_id = static_cast<int>(rb->u(4));
    if (rb->u(2) != 3) { /* vps_reserved_three_2bits */
        err_ = HevcPsError::Syntax;
        return false;
    }
    vps_max_layers_[vps_id] = static_cast<int>(rb->u(6)) + 1;
    const int max_sub_layers = static_cast<int>(rb->u(3)) + 1;
    rb->u1(); /* vps_temporal_id_nesting_flag */
    if (rb->u(16) != 0xffff) { /* vps_reserved_0xffff_16bits */
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (max_sub_layers > kHevcMaxSubLayers) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    HevcPtl ptl;
    if (!parse_ptl(rb, &ptl, max_sub_layers)) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int first_layer = rb->u1() ? 0 : max_sub_layers - 1;
    for (int i = first_layer; i < max_sub_layers; ++i) {
        const uint32_t max_dec = rb->ue() + 1;
        rb->ue(); /* num_reorder_pics */
        rb->ue(); /* max_latency_increase_plus1 */
        if (!max_dec || max_dec > static_cast<unsigned>(kHevcMaxRefs)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
    }
    const int max_layer_id = static_cast<int>(rb->u(6));
    const uint32_t layer_sets = rb->ue() + 1;
    if (layer_sets < 1 || layer_sets > 1024) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    for (unsigned i = 1; i < layer_sets; ++i)
        for (int j = 0; j <= max_layer_id; ++j) rb->u1();
    if (rb->u1()) { /* vps_timing_info_present_flag */
        rb->u(32);  /* vps_num_units_in_tick */
        rb->u(32);  /* vps_time_scale */
        if (rb->u1()) rb->ue(); /* vps_poc_proportional_to_timing_flag */
        const uint32_t hrd_sets = rb->ue();
        for (uint32_t i = 0; i < std::min(hrd_sets, 1024u); ++i) {
            rb->ue(); /* hrd_layer_set_idx */
            const int common = i ? static_cast<int>(rb->u1()) : 1;
            if (!skip_hrd_parameters(rb, common, max_sub_layers)) {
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

/* ---- SPS ---------------------------------------------------------- */

bool HevcParamSets::put_sps(BitReader* rb) {
    err_ = HevcPsError::None;
    last_sps_valid_ = false;
    HevcSps sps{};
    sps.vps_id = static_cast<int>(rb->u(4));
    if (!vps_valid(sps.vps_id)) {
        err_ = HevcPsError::Syntax; /* the SPS references an absent VPS */
        return false;
    }
    sps.max_sub_layers = static_cast<int>(rb->u(3)) + 1;
    if (sps.max_sub_layers > kHevcMaxSubLayers) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    sps.temporal_id_nesting_flag = static_cast<int>(rb->u1());
    if (!parse_ptl(rb, &sps.ptl, sps.max_sub_layers)) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int sps_id = static_cast<int>(rb->ue());
    if (sps_id < 0 || sps_id >= kHevcMaxSpsCount) {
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
        sps.height >= (1 << 20) || (sps.width & 3) || (sps.height & 3)) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (rb->u1()) { /* conformance_window_flag */
        const int sub_width = chroma_sub_width(sps.chroma_format_idc);
        const int sub_height = chroma_sub_height(sps.chroma_format_idc);
        sps.pic_conf_win.left = rb->ue() * static_cast<unsigned>(sub_width);
        sps.pic_conf_win.right = rb->ue() * static_cast<unsigned>(sub_width);
        sps.pic_conf_win.top = rb->ue() * static_cast<unsigned>(sub_height);
        sps.pic_conf_win.bottom =
            rb->ue() * static_cast<unsigned>(sub_height);
        sps.output_window = sps.pic_conf_win;
    }
    sps.bit_depth = static_cast<int>(rb->ue()) + 8;
    if (sps.bit_depth > 16) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int chroma_depth = static_cast<int>(rb->ue()) + 8;
    if (chroma_depth > 16) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    if (sps.chroma_format_idc && chroma_depth != sps.bit_depth) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    sps.bit_depth_chroma = chroma_depth;
    sps.log2_max_poc_lsb = static_cast<int>(rb->ue()) + 4;
    if (sps.log2_max_poc_lsb > 16) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    const int first_layer = rb->u1() ? 0 : sps.max_sub_layers - 1;
    for (int i = first_layer; i < sps.max_sub_layers; ++i) {
        sps.max_dec_pic_buffering[i] = static_cast<int>(rb->ue() + 1);
        sps.num_reorder_pics[i] = static_cast<int>(rb->ue());
        rb->ue(); /* max_latency_increase_plus1 */
        if (sps.max_dec_pic_buffering[i] > kHevcMaxRefs) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        if (sps.num_reorder_pics[i] >
            sps.max_dec_pic_buffering[i] - 1) {
            /* The reorder window bounds the buffer requirement: derive
             * the buffering from it instead of refusing the stream. */
            sps.max_dec_pic_buffering[i] = sps.num_reorder_pics[i] + 1;
        }
    }
    for (int i = 0; i < first_layer; ++i) {
        sps.max_dec_pic_buffering[i] = sps.max_dec_pic_buffering[first_layer];
        sps.num_reorder_pics[i] = sps.num_reorder_pics[first_layer];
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
        if (rb->u1() && !parse_scaling_list_data(rb, &sps.scaling_list)) {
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
    for (int i = 0; i < sps.nb_st_rps; ++i) {
        if (!parse_short_term_rps(rb, &sps.st_rps[i], sps, 0)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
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
    if (rb->u1()) { /* vui_parameters_present_flag */
        HevcWindow default_display;
        if (!parse_vui(rb, &sps, &default_display)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
        sps.output_window.left += default_display.left;
        sps.output_window.right += default_display.right;
        sps.output_window.top += default_display.top;
        sps.output_window.bottom += default_display.bottom;
    }
    sps.sps_extension_present_flag = static_cast<int>(rb->u1());
    if (sps.sps_extension_present_flag) {
        sps.sps_range_extension_flag = static_cast<int>(rb->u1());
        sps.sps_multilayer_extension_flag = static_cast<int>(rb->u1());
        sps.sps_3d_extension_flag = static_cast<int>(rb->u1());
        sps.sps_scc_extension_flag = static_cast<int>(rb->u1());
        rb->u(4); /* sps_extension_4bits */
        if (sps.sps_range_extension_flag) {
            for (int i = 0; i < 9; ++i) rb->u1(); /* rext flags */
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
            sps.sps_curr_pic_ref_enabled_flag = static_cast<int>(rb->u1());
            if (rb->u1()) { /* sps_palette_predictor_initializers_present */
                rb->ue();   /* palette_max_size */
                rb->ue();   /* delta_palette_max_predictor_size */
                if (rb->u1()) { /* initializers_present */
                    const int count = static_cast<int>(rb->ue() + 1);
                    if (count > 128) {
                        err_ = HevcPsError::Syntax;
                        return false;
                    }
                    const int components = sps.chroma_format_idc ? 3 : 1;
                    for (int component = 0; component < components;
                         ++component) {
                        const int bits = component ? sps.bit_depth_chroma
                                                   : sps.bit_depth;
                        for (int i = 0; i < count; ++i) rb->u(bits);
                    }
                }
            }
            rb->u(2); /* motion_vector_resolution_control_idc */
            rb->u1(); /* intra_boundary_filtering_disabled_flag */
        }
    }
    /* Out-of-range crop: show the whole surface instead. */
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
    /* An identical re-sent SPS keeps the original store and its
     * dependent PPSes. */
    last_sps_id_ = sps_id;
    last_sps_valid_ = true;
    if (sps_valid_[sps_id] && sps_[sps_id].same_as(sps)) return true;
    remove_sps_dependent_pps(sps_id);
    sps_[sps_id] = sps;
    sps_valid_[sps_id] = true;
    return true;
}

/* ---- PPS ---------------------------------------------------------- */

bool HevcParamSets::put_pps(BitReader* rb) {
    err_ = HevcPsError::None;
    HevcPps pps{};
    pps.loop_filter_across_tiles_enabled_flag = 1;
    pps.num_tile_columns = 1;
    pps.num_tile_rows = 1;
    pps.uniform_spacing_flag = 1;

    const int pps_id = static_cast<int>(rb->ue());
    if (pps_id < 0 || pps_id >= kHevcMaxPpsCount) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.pps_id = pps_id;
    pps.sps_id = static_cast<int>(rb->ue());
    if (pps.sps_id < 0 || pps.sps_id >= kHevcMaxSpsCount ||
        !sps_valid_[pps.sps_id]) {
        err_ = HevcPsError::Syntax; /* the PPS references an absent SPS */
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
        const int columns_minus1 = static_cast<int>(rb->ue());
        const int rows_minus1 = static_cast<int>(rb->ue());
        if (columns_minus1 < 0 || rows_minus1 < 0 ||
            columns_minus1 >= sps.ctb_width ||
            rows_minus1 >= sps.ctb_height || columns_minus1 + 1 > 20 ||
            rows_minus1 + 1 > 22) {
            /* The syntactically valid but wider-than-contract tile
             * grids are Contract; negative (overread) values are
             * Syntax. */
            err_ = columns_minus1 < 0 || rows_minus1 < 0
                       ? HevcPsError::Syntax
                       : HevcPsError::Contract;
            return false;
        }
        pps.num_tile_columns = columns_minus1 + 1;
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
        if (!parse_scaling_list_data(rb, &pps.scaling_list)) {
            err_ = HevcPsError::Syntax;
            return false;
        }
    }
    pps.lists_modification_present_flag = static_cast<int>(rb->u1());
    const int parallel_merge_minus2 = static_cast<int>(rb->ue());
    if (parallel_merge_minus2 > sps.log2_ctb_size) {
        err_ = HevcPsError::Syntax;
        return false;
    }
    pps.log2_parallel_merge_level = parallel_merge_minus2 + 2;
    pps.slice_header_extension_present_flag = static_cast<int>(rb->u1());
    pps.pps_extension_present_flag = static_cast<int>(rb->u1());
    if (pps.pps_extension_present_flag) {
        pps.pps_range_extensions_flag = static_cast<int>(rb->u1());
        pps.pps_multilayer_extension_flag = static_cast<int>(rb->u1());
        pps.pps_3d_extension_flag = static_cast<int>(rb->u1());
        pps.pps_scc_extension_flag = static_cast<int>(rb->u1());
        rb->u(4); /* pps_extension_4bits */
        if (sps.ptl.profile_idc >= 4 && pps.pps_range_extensions_flag) {
            if (!parse_pps_range_extension(rb, &pps, sps)) {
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
    /* Uniform tile spacing is inferred when no explicit widths were
     * coded (7.4.3.2.2). */
    if (pps.uniform_spacing_flag) {
        for (int i = 0; i < pps.num_tile_columns; ++i) {
            pps.column_width[i] =
                ((i + 1) * sps.ctb_width) / pps.num_tile_columns -
                (i * sps.ctb_width) / pps.num_tile_columns;
        }
        for (int i = 0; i < pps.num_tile_rows; ++i) {
            pps.row_height[i] =
                ((i + 1) * sps.ctb_height) / pps.num_tile_rows -
                (i * sps.ctb_height) / pps.num_tile_rows;
        }
    }
    if (rb->bits_left() < 0) {
        /* A truncated extension leaves the PPS prefix intact, which is
         * everything slice parsing needs; keep the PPS with a warning
         * (conformance vector PS_A_VIDYO_3 rides this shape). */
        ULOG_WARN("parse: PPS overread by %d bits, kept", -rb->bits_left());
    }
    pps_[pps_id] = pps;
    pps_valid_[pps_id] = true;
    return true;
}

} // namespace parse
} // namespace ucodec
