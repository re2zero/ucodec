// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 SPS/PPS parsing from ITU-T Rec. H.264.
 * See h264_ps.h for the clause map. */
#include "h264_ps.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace ucodec {
namespace parse {

namespace {

/* Default 4x4 scaling lists: Table 7-3 (Intra Y/Cb/Cr) and Table 7-4
 * (Inter Y/Cb/Cr). The zig-zag index order matches the list order in
 * 7.3.2.1.1.1. */
constexpr uint8_t kDefaultScaling4[2][16] = {
    {6, 13, 20, 28, 13, 20, 28, 32, 20, 28, 32, 37, 28, 32, 37, 42},
    {10, 14, 20, 24, 14, 20, 24, 27, 20, 24, 27, 30, 24, 27, 30, 34},
};

/* Default 8x8 scaling lists: Table 7-4 (Intra Y and Inter Y). */
constexpr uint8_t kDefaultScaling8[2][64] = {
    {6, 10, 13, 16, 18, 23, 25, 27, 10, 11, 16, 18, 23, 25, 27, 29,
     13, 16, 18, 23, 25, 27, 29, 31, 16, 18, 23, 25, 27, 29, 31, 33,
     18, 23, 25, 27, 29, 31, 33, 36, 23, 25, 27, 29, 31, 33, 36, 38,
     25, 27, 29, 31, 33, 36, 38, 40, 27, 29, 31, 33, 36, 38, 40, 42},
    {9, 13, 15, 17, 19, 21, 22, 24, 13, 13, 17, 19, 21, 22, 24, 25,
     15, 17, 19, 21, 22, 24, 25, 27, 17, 19, 21, 22, 24, 25, 27, 28,
     19, 21, 22, 24, 25, 27, 28, 30, 21, 22, 24, 25, 27, 28, 30, 32,
     22, 24, 25, 27, 28, 30, 32, 33, 24, 25, 27, 28, 30, 32, 33, 35},
};

/* Scan order of 7.3.2.1.1.1: diagonal traversal of the NxN matrix,
 * direction alternating per diagonal (the zig-zag of Figures 8-13 and
 * 8-14). Generated from the geometry instead of stored as a table. */
template <int N>
constexpr std::array<uint8_t, N * N> make_zigzag_scan() {
    std::array<uint8_t, N * N> scan{};
    int index = 0;
    for (int diagonal = 0; diagonal <= 2 * (N - 1); ++diagonal) {
        const int low = diagonal > N - 1 ? diagonal - (N - 1) : 0;
        const int high = diagonal < N ? diagonal : N - 1;
        if ((diagonal & 1) == 0) {
            for (int y = low; y <= high; ++y)
                scan[index++] =
                    static_cast<uint8_t>(y * N + (diagonal - y));
        } else {
            for (int y = high; y >= low; --y)
                scan[index++] =
                    static_cast<uint8_t>(y * N + (diagonal - y));
        }
    }
    return scan;
}

constexpr auto kZigzag4x4 = make_zigzag_scan<4>();
constexpr auto kZigzag8x8 = make_zigzag_scan<8>();

/* The PPS tail exists only for the high family; baseline/main/extended
 * profiles that enable the transform bypass may still carry it
 * (7.3.2.2). */
bool pps_has_optional_tail(const H264Sps& sps) {
    const int profile = sps.profile_idc;
    return !((profile == 66 || profile == 77 || profile == 88) &&
             !sps.transform_bypass);
}

/* HRD parameters (E.1.2) - skipped bit-exactly, the host keeps no HRD
 * state. */
bool skip_hrd(BitReader* rb) {
    const uint32_t cpb_cnt = rb->ue();
    if (cpb_cnt == 0xffffffffu || cpb_cnt > 32) return false;
    rb->u(4); /* bit_rate_scale */
    rb->u(4); /* cpb_size_scale */
    for (uint32_t i = 0; i < cpb_cnt; ++i) {
        rb->ue(); /* bit_rate_value_minus1 */
        rb->ue(); /* cpb_size_value_minus1 */
        rb->u1(); /* cbr_flag */
    }
    rb->u(5); /* initial_cpb_removal_delay_length_minus1 */
    rb->u(5); /* cpb_removal_delay_length_minus1 */
    rb->u(5); /* dpb_output_delay_length_minus1 */
    rb->u(5); /* time_offset_length */
    return !rb->overread();
}

/* VUI parameters (E.1.2). Only the colour description and the
 * bitstream restriction fields are retained. */
bool parse_vui(BitReader* rb, H264Sps* sps) {
    if (rb->u1()) { /* aspect_ratio_info_present_flag */
        if (rb->u(8) == 255) { /* Extended_SAR */
            rb->u(16); /* sar_width */
            rb->u(16); /* sar_height */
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
    if (rb->u1()) { /* timing_info_present_flag */
        rb->u(32);  /* num_units_in_tick */
        rb->u(32);  /* time_scale */
        rb->u1();   /* fixed_frame_rate_flag */
    }
    const bool nal_hrd = rb->u1() != 0;
    if (nal_hrd && !skip_hrd(rb)) return false;
    const bool vcl_hrd = rb->u1() != 0;
    if (vcl_hrd && !skip_hrd(rb)) return false;
    if (nal_hrd || vcl_hrd) rb->u1(); /* low_delay_hrd_flag */
    rb->u1();                         /* pic_struct_present_flag */
    if (rb->overread()) return false;
    /* Encoders may end a VUI right here; only parse the restriction
     * block when RBSP data remains. */
    if (!rb->more_rbsp_data()) return true;
    sps->bitstream_restriction_flag = static_cast<int>(rb->u1());
    if (!sps->bitstream_restriction_flag) return true;
    rb->u1(); /* motion_vectors_over_pic_boundaries_flag */
    rb->ue(); /* max_bytes_per_pic_denom */
    rb->ue(); /* max_bits_per_mb_denom */
    rb->ue(); /* log2_max_mv_length_horizontal */
    rb->ue(); /* log2_max_mv_length_vertical */
    const uint32_t reorder = rb->ue();
    rb->ue(); /* max_dec_frame_buffering */
    if (rb->overread()) {
        sps->bitstream_restriction_flag = 0;
        sps->num_reorder_frames = 0;
        return false;
    }
    /* The DPB capacity bound of the contract (16 frames). */
    if (reorder > 16) return false;
    sps->num_reorder_frames = static_cast<int>(reorder);
    return true;
}

/* One scaling list (7.3.2.1.1.1). `fallback` is used when the present
 * flag is zero; `spec_default` is selected by the leading zero-delta
 * convention (useDefaultScalingMatrixFlag). */
bool decode_scaling_list(BitReader* rb, uint8_t* factors, int size,
                         const uint8_t* spec_default,
                         const uint8_t* fallback) {
    const bool present = rb->u1() != 0;
    if (!present) {
        if (factors != fallback)
            std::memcpy(factors, fallback, static_cast<size_t>(size));
        return true;
    }
    const uint8_t* scan = size == 16 ? kZigzag4x4.data() : kZigzag8x8.data();
    int last_scale = 8;
    int next_scale = 8;
    for (int i = 0; i < size; ++i) {
        if (next_scale != 0) {
            const int32_t delta = rb->se();
            if (delta < -128 || delta > 127 || rb->overread()) return false;
            next_scale = (last_scale + delta) & 0xff;
            if (i == 0 && next_scale == 0) {
                std::memcpy(factors, spec_default, static_cast<size_t>(size));
                break;
            }
        }
        last_scale = next_scale == 0 ? last_scale : next_scale;
        factors[scan[i]] = static_cast<uint8_t>(last_scale);
    }
    return true;
}

/* Table A-1 MaxDpbMbs per level_idc, and the output reorder default:
 * when the stream carries no bitstream restriction, the level's DPB
 * capacity bounds the reorder window (capped at 15). */
int default_reorder_window(int level_idc, int mb_width, int mb_height) {
    static constexpr int kLevelMaxDpb[][2] = {
        {10, 396},   {11, 396},   {12, 396},   {13, 396},
        {20, 396},   {21, 792},   {22, 1620},  {30, 1620},
        {31, 3600},  {32, 5100},  {40, 16320}, {41, 16800},
        {42, 16320}, {45, 32400}, {50, 64800}, {51, 77760},
        {52, 87040},
    };
    const long long mbs =
        static_cast<long long>(mb_width) * static_cast<long long>(mb_height);
    for (const auto& level : kLevelMaxDpb) {
        if (level[0] == level_idc) {
            if (!mbs) return 15;
            return static_cast<int>(std::min<long long>(level[1] / mbs, 15));
        }
    }
    return 15;
}

} // namespace

bool H264ParamSets::put_sps(BitReader* rb) {
    last_sps_valid_ = false; /* a failed parse reports no last SPS */
    H264Sps sps;
    sps.profile_idc = static_cast<int>(rb->u(8));
    sps.constraint_set_flags = static_cast<int>(rb->u(8));
    sps.level_idc = static_cast<int>(rb->u(8));
    const uint32_t sps_id = rb->ue();
    if (sps_id >= 32) return false;
    sps.sps_id = static_cast<int>(sps_id);
    /* Unity matrices until an explicit list replaces them. */
    std::memset(sps.scaling_matrix4, 16, sizeof(sps.scaling_matrix4));
    std::memset(sps.scaling_matrix8, 16, sizeof(sps.scaling_matrix8));

    if (h264_high_family_profile(sps.profile_idc)) {
        const uint32_t chroma = rb->ue();
        if (chroma > 3) return false;
        sps.chroma_format_idc = static_cast<int>(chroma);
        if (sps.chroma_format_idc == 3) {
            sps.residual_color_transform_flag =
                static_cast<int>(rb->u1()); /* separate_colour_plane */
            if (sps.residual_color_transform_flag) return false;
        }
        /* The direct-decode contract is 8-bit: consume the fields, then
         * require zero. */
        const uint32_t luma_depth = rb->ue();
        const uint32_t chroma_depth = rb->ue();
        if (luma_depth > 12 || chroma_depth > 12 ||
            luma_depth != chroma_depth || luma_depth != 0)
            return false;
        sps.transform_bypass = static_cast<int>(rb->u1());
        if (rb->u1()) { /* seq_scaling_matrix_present_flag */
            /* Matrices 0..5 are 4x4 (Intra Y/Cb/Cr, Inter Y/Cb/Cr);
             * 6..7 are 8x8 (Intra Y, Inter Y). Chroma 4:4:4 would add
             * four more 4x4 lists, but that shape is outside the
             * contract and rejected below. */
            for (int i = 0; i < 6; ++i) {
                if (!decode_scaling_list(rb, sps.scaling_matrix4[i], 16,
                                         kDefaultScaling4[i / 3],
                                         kDefaultScaling4[i / 3]))
                    return false;
            }
            for (int i = 0; i < 2; ++i) {
                if (!decode_scaling_list(rb, sps.scaling_matrix8[i], 64,
                                         kDefaultScaling8[i],
                                         kDefaultScaling8[i]))
                    return false;
            }
        }
    } else {
        sps.chroma_format_idc = 1;
    }

    const uint32_t log2_frame_num = rb->ue();
    if (log2_frame_num > 12) return false;
    sps.log2_max_frame_num = static_cast<int>(log2_frame_num) + 4;
    const uint32_t poc_type = rb->ue();
    if (poc_type > 2) return false;
    sps.poc_type = static_cast<int>(poc_type);
    if (sps.poc_type == 0) {
        const uint32_t log2_poc = rb->ue();
        if (log2_poc > 12) return false;
        sps.log2_max_poc_lsb = static_cast<int>(log2_poc) + 4;
    } else if (sps.poc_type == 1) {
        sps.delta_pic_order_always_zero_flag = static_cast<int>(rb->u1());
        sps.offset_for_non_ref_pic = static_cast<int>(rb->se());
        sps.offset_for_top_to_bottom_field = static_cast<int>(rb->se());
        const uint32_t cycle = rb->ue();
        if (cycle >= 256) return false;
        sps.poc_cycle_length = static_cast<int>(cycle);
        for (int i = 0; i < sps.poc_cycle_length; ++i)
            sps.offset_for_ref_frame[i] = static_cast<int>(rb->se());
    }

    const uint32_t refs = rb->ue();
    if (refs > 16) return false;
    sps.ref_frame_count = static_cast<int>(refs);
    sps.gaps_in_frame_num_allowed_flag = static_cast<int>(rb->u1());
    const uint32_t width_mbs = rb->ue();
    const uint32_t height_units = rb->ue();
    sps.mb_width = static_cast<int>(width_mbs) + 1;
    sps.mb_height = static_cast<int>(height_units) + 1;
    sps.frame_mbs_only_flag = static_cast<int>(rb->u1());
    if (!sps.frame_mbs_only_flag) {
        if (sps.mb_height >= (1 << 11)) return false;
        sps.mb_height *= 2;
        sps.mb_aff = static_cast<int>(rb->u1());
    }
    if (sps.mb_width > (1 << 12) || sps.mb_height > (1 << 12)) return false;
    sps.direct_8x8_inference_flag = static_cast<int>(rb->u1());

    if (rb->u1()) { /* frame_cropping_flag */
        const uint32_t left = rb->ue();
        const uint32_t right = rb->ue();
        const uint32_t top = rb->ue();
        const uint32_t bottom = rb->ue();
        /* Crop units depend on the chroma sampling and on whether the
         * picture is frame-coded (7.4.2.1.1). */
        const int chroma = sps.chroma_format_idc;
        const int sub_width_c = (chroma == 1 || chroma == 2) ? 2 : 1;
        const int sub_height_c = chroma == 1 ? 2 : 1;
        const int crop_unit_x = sub_width_c;
        const int crop_unit_y =
            sub_height_c * (sps.frame_mbs_only_flag ? 1 : 2);
        const uint32_t coded_width =
            static_cast<uint32_t>(16 * sps.mb_width);
        const uint32_t coded_height =
            static_cast<uint32_t>(16 * sps.mb_height);
        if ((left + right) * static_cast<uint32_t>(crop_unit_x) >=
                coded_width ||
            (top + bottom) * static_cast<uint32_t>(crop_unit_y) >=
                coded_height)
            return false;
        sps.crop_left = static_cast<int>(left * crop_unit_x);
        sps.crop_right = static_cast<int>(right * crop_unit_x);
        sps.crop_top = static_cast<int>(top * crop_unit_y);
        sps.crop_bottom = static_cast<int>(bottom * crop_unit_y);
    }
    if (rb->u1() && !parse_vui(rb, &sps)) return false;
    if (rb->overread()) return false;

    if (!sps.bitstream_restriction_flag && sps.ref_frame_count)
        sps.num_reorder_frames =
            default_reorder_window(sps.level_idc, sps.mb_width, sps.mb_height);

    sps_[sps.sps_id] = sps;
    sps_valid_[sps.sps_id] = true;
    last_sps_id_ = sps.sps_id;
    last_sps_valid_ = true;
    return true;
}

bool H264ParamSets::put_pps(BitReader* rb) {
    H264Pps pps;
    const uint32_t pps_id = rb->ue();
    const uint32_t sps_id = rb->ue();
    if (pps_id >= 256 || sps_id >= 32) return false;
    pps.pps_id = static_cast<int>(pps_id);
    pps.sps_id = static_cast<int>(sps_id);
    const H264Sps* ref_sps = sps(pps.sps_id);
    if (!ref_sps) return false; /* PPS before its SPS */
    const H264Sps& sps = *ref_sps;

    std::memcpy(pps.scaling_list4x4, sps.scaling_matrix4,
                sizeof(pps.scaling_list4x4));
    std::memcpy(pps.scaling_list8x8, sps.scaling_matrix8,
                sizeof(pps.scaling_list8x8));

    pps.cabac = static_cast<int>(rb->u1());
    pps.pic_order_present = static_cast<int>(rb->u1());
    /* Flexible macroblock ordering is outside the contract. */
    if (rb->ue() != 0) return false;
    const uint32_t l0 = rb->ue();
    const uint32_t l1 = rb->ue();
    if (l0 > 31 || l1 > 31) return false;
    pps.ref_count[0] = static_cast<int>(l0) + 1;
    pps.ref_count[1] = static_cast<int>(l1) + 1;
    pps.weighted_pred = static_cast<int>(rb->u1());
    pps.weighted_bipred_idc = static_cast<int>(rb->u(2));
    pps.init_qp = static_cast<int>(rb->se()) + 26;
    pps.init_qs = static_cast<int>(rb->se()) + 26;
    pps.chroma_qp_index_offset[0] = static_cast<int>(rb->se());
    if (pps.chroma_qp_index_offset[0] < -12 ||
        pps.chroma_qp_index_offset[0] > 12)
        return false;
    pps.deblocking_filter_parameters_present = static_cast<int>(rb->u1());
    pps.constrained_intra_pred = static_cast<int>(rb->u1());
    pps.redundant_pic_cnt_present = static_cast<int>(rb->u1());

    pps.transform_8x8_mode = 0;
    pps.chroma_qp_index_offset[1] = pps.chroma_qp_index_offset[0];
    /* 7.3.2.2: the optional tail follows when RBSP data remains (and
     * the profile family allows it). */
    if (rb->more_rbsp_data() && pps_has_optional_tail(sps)) {
        pps.transform_8x8_mode = static_cast<int>(rb->u1());
        if (rb->u1()) { /* pic_scaling_matrix_present_flag */
            for (int i = 0; i < 6; ++i) {
                if (!decode_scaling_list(rb, pps.scaling_list4x4[i], 16,
                                         kDefaultScaling4[i / 3],
                                         pps.scaling_list4x4[i]))
                    return false;
            }
            for (int i = 0; i < 2; ++i) {
                if (!decode_scaling_list(rb, pps.scaling_list8x8[i], 64,
                                         kDefaultScaling8[i],
                                         pps.scaling_list8x8[i]))
                    return false;
            }
        }
        pps.chroma_qp_index_offset[1] = static_cast<int>(rb->se());
        if (pps.chroma_qp_index_offset[1] < -12 ||
            pps.chroma_qp_index_offset[1] > 12)
            return false;
    }
    if (rb->overread()) return false;

    pps_[pps.pps_id] = pps;
    pps_valid_[pps.pps_id] = true;
    return true;
}

} // namespace parse
} // namespace ucodec
