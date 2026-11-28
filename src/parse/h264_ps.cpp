// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2003 Michael Niedermayer
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "h264_ps.h"

#include <algorithm>
#include <cstring>

namespace ucodec {
namespace parse {

namespace {

/* Spec default scaling lists: used when an explicit list starts with a
 * 0 delta ("use default"), and as the fallback for absent lists inside
 * a present SPS matrix set (FFmpeg decode_scaling_matrices base[]). */
const uint8_t kDefaultScaling4[2][16] = {
    {6, 13, 20, 28, 13, 20, 28, 32, 20, 28, 32, 37, 28, 32, 37, 42},
    {10, 14, 20, 24, 14, 20, 24, 27, 20, 24, 27, 30, 24, 27, 30, 34},
};
const uint8_t kDefaultScaling8[2][64] = {
    {6, 10, 13, 16, 18, 23, 25, 27, 10, 11, 16, 18, 23, 25, 27, 29,
     13, 16, 18, 23, 25, 27, 29, 31, 16, 18, 23, 25, 27, 29, 31, 33,
     18, 23, 25, 27, 29, 31, 33, 36, 23, 25, 27, 29, 31, 33, 36, 38,
     25, 27, 29, 31, 33, 36, 38, 40, 27, 29, 31, 33, 36, 38, 40, 42},
    {9, 13, 15, 17, 19, 21, 22, 24, 13, 13, 17, 19, 21, 22, 24, 25,
     15, 17, 19, 21, 22, 24, 25, 27, 17, 19, 21, 22, 24, 25, 27, 28,
     19, 21, 22, 24, 25, 27, 28, 30, 21, 22, 24, 25, 27, 28, 30, 32,
     22, 24, 25, 27, 28, 30, 32, 33, 24, 25, 27, 28, 30, 32, 33, 35},
};

/* Zig-zag scan positions: 4x4 lists ride the 2D zigzag (ff_zigzag_scan
 * shape), 8x8 lists the direct scan (ff_zigzag_direct). */
const uint8_t kZigzagScan16[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15,
};

const uint8_t kZigzagDirect64[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* The trailing transform_8x8/scaling/second_chroma block exists only
 * for the high-family profiles (FFmpeg more_rbsp_data_in_pps). */
bool more_rbsp_data_in_pps(const H264Sps& sps) {
    const int p = sps.profile_idc;
    return !((p == 66 || p == 77 || p == 88) && !sps.transform_bypass);
}

/* One HRD parameter set body (skipped bit-exactly). */
bool parse_hrd(BitReader* rb) {
    const uint32_t cpb_cnt = rb->ue();
    if (cpb_cnt == 0xffffffffu || cpb_cnt > 32) return false;
    rb->u(4); /* bit_rate_scale */
    rb->u(4); /* cpb_size_scale */
    for (uint32_t i = 0; i < cpb_cnt; ++i) {
        rb->ue(); /* bit_rate_value_minus1 */
        rb->ue(); /* cpb_size_value_minus1 */
        rb->u1(); /* cbr_flag */
    }
    rb->u(5); /* initial_cpb_removal_delay_length */
    rb->u(5); /* cpb_removal_delay_length */
    rb->u(5); /* dpb_output_delay_length */
    rb->u(5); /* time_offset_length */
    return !rb->overread();
}

/* VUI: everything is skipped bit-exactly; only the bitstream
 * restriction fields and the colour description are kept (FFmpeg
 * decode_vui_parameters; P1-6). */
bool parse_vui(BitReader* rb, H264Sps* sps) {
    if (rb->u1()) { /* aspect_ratio_info_present */
        if (rb->u(8) == 255) { /* extended_sar */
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
    if (rb->u1()) { /* timing_info */
        rb->u(32);
        rb->u(32);
        rb->u1(); /* fixed_frame_rate_flag */
    }
    const bool nal_hrd = rb->u1() != 0;
    if (nal_hrd && !parse_hrd(rb)) return false;
    const bool vcl_hrd = rb->u1() != 0;
    if (vcl_hrd && !parse_hrd(rb)) return false;
    if (nal_hrd || vcl_hrd) rb->u1(); /* low_delay_hrd_flag */
    rb->u1();                         /* pic_struct_present */
    if (rb->overread()) return false;
    if (!rb->more_rbsp_data()) return true;
    sps->bitstream_restriction_flag = static_cast<int>(rb->u1());
    if (sps->bitstream_restriction_flag) {
        rb->u1(); /* motion_vectors_over_pic_boundaries */
        rb->ue(); /* max_bytes_per_pic_denom */
        rb->ue(); /* max_bits_per_mb_denom */
        rb->ue(); /* log2_max_mv_length_horizontal */
        rb->ue(); /* log2_max_mv_length_vertical */
        sps->num_reorder_frames = static_cast<int>(rb->ue());
        rb->ue(); /* max_dec_frame_buffering */
        if (rb->overread()) {
            sps->num_reorder_frames = 0;
            sps->bitstream_restriction_flag = 0;
            return false;
        }
        /* FFmpeg clips illegal values to 16; we reject (the direct
         * decoder hands malformed streams to the fallback chain). */
        if (sps->num_reorder_frames > 16) return false;
    }
    return true;
}

} // namespace

/* One explicit scaling list. Absent flag -> the caller's fallback list
 * (SPS: spec defaults; PPS: the inherited SPS lists). Present: se()
 * deltas in zigzag order; a leading 0 delta selects the spec default
 * (FFmpeg decode_scaling_list). */
static bool decode_scaling_list(BitReader* rb, uint8_t* factors, int size,
                                const uint8_t* jvt_default,
                                const uint8_t* fallback) {
    const bool present = rb->u1() != 0;
    if (!present) {
        if (factors != fallback)
            std::memcpy(factors, fallback, static_cast<size_t>(size));
        return true;
    }
    const uint8_t* scan = size == 16 ? kZigzagScan16 : kZigzagDirect64;
    int last = 8, next = 8;
    for (int i = 0; i < size; ++i) {
        if (next) {
            const int32_t v = rb->se();
            if (v < -128 || v > 127 || rb->overread()) return false;
            next = (last + v) & 0xff;
        }
        if (i == 0 && next == 0) {
            std::memcpy(factors, jvt_default, static_cast<size_t>(size));
            break;
        }
        last = factors[scan[i]] = static_cast<uint8_t>(next ? next : last);
    }
    return true;
}

bool H264ParamSets::put_sps(BitReader* rb) {
    last_sps_valid_ = false; /* a failed parse reports no last SPS */
    H264Sps sps;
    sps.profile_idc = static_cast<int>(rb->u(8));
    sps.constraint_set_flags = static_cast<int>(rb->u(8));
    sps.level_idc = static_cast<int>(rb->u(8));
    sps.sps_id = static_cast<int>(rb->ue());
    if (sps.sps_id >= 32) return false;
    /* Unity default matrices; explicit lists overwrite. */
    std::memset(sps.scaling_matrix4, 16, sizeof(sps.scaling_matrix4));
    std::memset(sps.scaling_matrix8, 16, sizeof(sps.scaling_matrix8));

    if (h264_high_family_profile(sps.profile_idc)) {
        sps.chroma_format_idc = static_cast<int>(rb->ue());
        if (sps.chroma_format_idc > 3) return false;
        if (sps.chroma_format_idc == 3) {
            sps.residual_color_transform_flag = static_cast<int>(rb->u1());
            if (sps.residual_color_transform_flag) return false;
        }
        /* bit_depth_luma/chroma_minus8: consume bit-exactly; the
         * direct decode contract is 8-bit only (nonzero rejected -
         * the build session would refuse the stream anyway). */
        const uint32_t bd_l = rb->ue();
        const uint32_t bd_c = rb->ue();
        if (bd_l > 12 || bd_c > 12 || bd_l != bd_c || bd_l != 0)
            return false;
        sps.transform_bypass = static_cast<int>(rb->u1());
        /* seq_scaling_matrix_present: 8 lists for 4:2:0/4:2:2 (the
         * 12-list 4:4:4 form is outside the output contract; a 4:4:4
         * stream is rejected whole further down). */
        if (rb->u1()) {
            for (int i = 0; i < 6; ++i)
                if (!decode_scaling_list(rb, sps.scaling_matrix4[i], 16,
                                         kDefaultScaling4[i / 3],
                                         kDefaultScaling4[i / 3]))
                    return false;
            for (int i = 0; i < 2; ++i)
                if (!decode_scaling_list(rb, sps.scaling_matrix8[i], 64,
                                         kDefaultScaling8[i],
                                         kDefaultScaling8[i]))
                    return false;
        }
    } else {
        sps.chroma_format_idc = 1;
    }

    const uint32_t l2mfn4 = rb->ue();
    if (l2mfn4 > 12) return false;
    sps.log2_max_frame_num = static_cast<int>(l2mfn4) + 4;
    sps.poc_type = static_cast<int>(rb->ue());
    if (sps.poc_type == 0) {
        const uint32_t t = rb->ue();
        if (t > 12) return false;
        sps.log2_max_poc_lsb = static_cast<int>(t) + 4;
    } else if (sps.poc_type == 1) {
        sps.delta_pic_order_always_zero_flag = static_cast<int>(rb->u1());
        sps.offset_for_non_ref_pic = static_cast<int>(rb->se());
        sps.offset_for_top_to_bottom_field = static_cast<int>(rb->se());
        sps.poc_cycle_length = static_cast<int>(rb->ue());
        if (sps.poc_cycle_length < 0 || sps.poc_cycle_length >= 256)
            return false;
        for (int i = 0; i < sps.poc_cycle_length; ++i)
            sps.offset_for_ref_frame[i] = static_cast<int>(rb->se());
    } else if (sps.poc_type != 2) {
        return false;
    }

    sps.ref_frame_count = static_cast<int>(rb->ue());
    if (sps.ref_frame_count > 16) return false;
    sps.gaps_in_frame_num_allowed_flag = static_cast<int>(rb->u1());
    sps.mb_width = static_cast<int>(rb->ue()) + 1;
    sps.mb_height = static_cast<int>(rb->ue()) + 1;
    sps.frame_mbs_only_flag = static_cast<int>(rb->u1());
    if (!sps.frame_mbs_only_flag) {
        if (sps.mb_height >= (1 << 11)) return false;
        sps.mb_height *= 2;
        sps.mb_aff = static_cast<int>(rb->u1());
    }
    if (sps.mb_width > 1 << 12 || sps.mb_height > 1 << 12) return false;
    sps.direct_8x8_inference_flag = static_cast<int>(rb->u1());

    if (rb->u1()) { /* frame_cropping_flag */
        const uint32_t cl = rb->ue(), cr = rb->ue(), ct = rb->ue(),
                       cb = rb->ue();
        const int vsub = sps.chroma_format_idc == 1 ? 1 : 0;
        const int hsub =
            (sps.chroma_format_idc == 1 || sps.chroma_format_idc == 2) ? 1
                                                                       : 0;
        const int step_x = 1 << hsub;
        const int step_y = (2 - sps.frame_mbs_only_flag) << vsub;
        if ((cl + cr) * step_x >= static_cast<uint32_t>(16 * sps.mb_width) ||
            (ct + cb) * step_y >=
                static_cast<uint32_t>(16 * sps.mb_height))
            return false;
        sps.crop_left = static_cast<int>(cl * step_x);
        sps.crop_right = static_cast<int>(cr * step_x);
        sps.crop_top = static_cast<int>(ct * step_y);
        sps.crop_bottom = static_cast<int>(cb * step_y);
    }
    if (rb->u1() && !parse_vui(rb, &sps)) return false;
    if (rb->overread()) return false;

    /* FFmpeg: without a VUI restriction the reorder window derives from
     * the level's MaxDpbMbs (clamped to 15) - the wrapper's output
     * delay shape for streams without bitstream_restriction. */
    if (!sps.bitstream_restriction_flag && sps.ref_frame_count) {
        sps.num_reorder_frames = 15;
        static const int kLevelMaxDpb[][2] = {
            {10, 396},   {11, 396},   {12, 396},   {13, 396},
            {20, 396},   {21, 792},   {22, 1620},  {30, 1620},
            {31, 3600},  {32, 5100},  {40, 16320}, {41, 16800},
            {42, 16320}, {45, 32400}, {50, 64800}, {51, 77760},
            {52, 87040},
        };
        for (const auto& lv : kLevelMaxDpb)
            if (lv[0] == sps.level_idc) {
                const int mbs = sps.mb_width * sps.mb_height;
                sps.num_reorder_frames =
                    mbs ? std::min(lv[1] / mbs, 15) : 15;
                break;
            }
    }

    sps_[sps.sps_id] = sps;
    sps_valid_[sps.sps_id] = true;
    last_sps_id_ = sps.sps_id;
    last_sps_valid_ = true;
    return true;
}

bool H264ParamSets::put_pps(BitReader* rb) {
    H264Pps pps;
    pps.pps_id = static_cast<int>(rb->ue());
    pps.sps_id = static_cast<int>(rb->ue());
    if (pps.pps_id >= 256 || pps.sps_id >= 32) return false;
    const H264Sps* ref_sps = sps(pps.sps_id);
    if (!ref_sps) return false; /* PPS before its SPS: refused like the bsf */
    const H264Sps& sps = *ref_sps;

    std::memcpy(pps.scaling_list4x4, sps.scaling_matrix4,
                sizeof(pps.scaling_list4x4));
    std::memcpy(pps.scaling_list8x8, sps.scaling_matrix8,
                sizeof(pps.scaling_list8x8));

    pps.cabac = static_cast<int>(rb->u1());
    pps.pic_order_present = static_cast<int>(rb->u1());
    if (rb->ue() != 0) return false; /* FMO: unsupported (FFmpeg too) */
    pps.ref_count[0] = static_cast<int>(rb->ue()) + 1;
    pps.ref_count[1] = static_cast<int>(rb->ue()) + 1;
    if (pps.ref_count[0] > 32 || pps.ref_count[1] > 32) return false;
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
    /* Spec 7.3.2.2 gates the trailing block on more_rbsp_data (FFmpeg
     * gates on profile + bits_left; identical on valid streams, and the
     * E4 lesson (second_chroma position) lives exactly here). */
    if (rb->more_rbsp_data() && more_rbsp_data_in_pps(sps)) {
        pps.transform_8x8_mode = static_cast<int>(rb->u1());
        if (rb->u1()) { /* pic_scaling_matrix_present */
            for (int i = 0; i < 6; ++i)
                if (!decode_scaling_list(rb, pps.scaling_list4x4[i], 16,
                                         kDefaultScaling4[i / 3],
                                         pps.scaling_list4x4[i]))
                    return false;
            for (int i = 0; i < 2; ++i)
                if (!decode_scaling_list(rb, pps.scaling_list8x8[i], 64,
                                         kDefaultScaling8[i],
                                         pps.scaling_list8x8[i]))
                    return false;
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
