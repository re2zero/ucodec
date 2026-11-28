// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 sequence/picture parameter set parsing (E5 host layer).
 *
 * Implemented from ITU-T Rec. H.264:
 *   7.3.2.1.1  sequence parameter set data
 *   7.3.2.1.1.1 scaling list data
 *   7.3.2.2    picture parameter set data
 *   E.1.2      VUI parameters
 *   7.4.2.1.1  sequence parameter set semantics
 *   7.4.2.2    picture parameter set semantics
 *   A.1/Table A-1  level limits (the default reorder window)
 *
 * The direct decode engines and the probe trial both parse through
 * here. Fields mirror the specification syntax; bounds are the
 * direct-decode contract (progressive 8-bit 4:2:0 and the high-profile
 * scaling lists), so shapes outside it are rejected at the parameter
 * set and the fallback chain owns them. The PPS carries the final
 * scaling lists (flat 16 when nothing is explicit) ready for the VA
 * IQ matrix buffer. */
#ifndef UCODEC_SRC_PARSE_H264_PS_H
#define UCODEC_SRC_PARSE_H264_PS_H

#include <cstdint>

#include "bitreader.h"

namespace ucodec {
namespace parse {

struct H264Sps {
    int profile_idc = 0;
    int constraint_set_flags = 0;
    int level_idc = 0;
    int sps_id = 0;
    int chroma_format_idc = 1;
    int residual_color_transform_flag = 0; /* separate_colour_plane_flag */
    int transform_bypass = 0; /* qpprime_y_zero_transform_bypass_flag */
    int log2_max_frame_num = 4;
    int poc_type = 0;
    int log2_max_poc_lsb = 4;
    int delta_pic_order_always_zero_flag = 0;
    int offset_for_non_ref_pic = 0;
    int offset_for_top_to_bottom_field = 0;
    int poc_cycle_length = 0;
    int offset_for_ref_frame[256] = {0};
    int ref_frame_count = 0; /* max_num_ref_frames, 0..16 */
    int gaps_in_frame_num_allowed_flag = 0;
    int mb_width = 0;
    int mb_height = 0; /* frame units already (2x when !frame_mbs_only) */
    int frame_mbs_only_flag = 1;
    int mb_aff = 0;
    int direct_8x8_inference_flag = 0;
    int crop_left = 0, crop_right = 0, crop_top = 0, crop_bottom = 0;
    /* The one bitstream-restriction field the host layer acts on: the
     * output reorder window. */
    int bitstream_restriction_flag = 0;
    int num_reorder_frames = 0;
    /* VUI colour description (P1-6), raw H.273 code points. Defaults
     * are the values an absent video_signal_type block implies. */
    int video_signal_type_present = 0;
    int video_format = 5; /* unspecified */
    int video_full_range_flag = 0;
    int colour_description_present = 0;
    int colour_primaries = 2;
    int transfer_characteristics = 2;
    int matrix_coefficients = 2;
    /* SPS-owned scaling lists (the PPS inherits them; flat 16 when
     * absent - unity to the driver). */
    uint8_t scaling_matrix4[6][16];
    uint8_t scaling_matrix8[2][64];
    /* display dimensions (cropped) */
    int width() const { return mb_width * 16 - crop_left - crop_right; }
    int height() const { return mb_height * 16 - crop_top - crop_bottom; }
    /* coded (surface) dimensions */
    int coded_width() const { return mb_width * 16; }
    int coded_height() const { return mb_height * 16; }
};

struct H264Pps {
    int pps_id = 0;
    int sps_id = 0;
    int cabac = 0;
    int pic_order_present = 0;
    int ref_count[2] = {1, 1}; /* default active reference counts */
    int weighted_pred = 0;
    int weighted_bipred_idc = 0;
    int init_qp = 26;
    int init_qs = 26;
    int chroma_qp_index_offset[2] = {0, 0};
    int deblocking_filter_parameters_present = 0;
    int constrained_intra_pred = 0;
    int redundant_pic_cnt_present = 0;
    int transform_8x8_mode = 0;
    /* final scaling lists in VA IQ-matrix form: flat 16 unless an
     * explicit SPS/PPS list was parsed */
    uint8_t scaling_list4x4[6][16];
    uint8_t scaling_list8x8[2][64];
};

/* Parameter set store: H.264 allows a stream to re-send SPS/PPS with
 * the same id mid-session (live resolution switches ride this). */
class H264ParamSets {
public:
    /* Parse one SPS NAL (RBSP after the NAL header byte). false = the
     * NAL is malformed or outside the direct-decode contract. */
    bool put_sps(BitReader* rb);
    /* Parse one PPS NAL. The referenced SPS must already be stored. */
    bool put_pps(BitReader* rb);

    const H264Sps* sps(int id) const {
        return id >= 0 && id < 32 && sps_valid_[id] ? &sps_[id] : nullptr;
    }
    const H264Pps* pps(int id) const {
        return id >= 0 && id < 256 && pps_valid_[id] ? &pps_[id] : nullptr;
    }
    /* The SPS of the most recent successful put_sps (P1-6 colour
     * tracker; nullptr when the last put_sps failed). */
    const H264Sps* last_sps() const {
        return last_sps_valid_ ? &sps_[last_sps_id_] : nullptr;
    }
    void reset() {
        for (bool& valid : sps_valid_) valid = false;
        for (bool& valid : pps_valid_) valid = false;
        last_sps_valid_ = false;
    }

private:
    H264Sps sps_[32];
    H264Pps pps_[256];
    bool sps_valid_[32] = {};
    bool pps_valid_[256] = {};
    int last_sps_id_ = 0;
    bool last_sps_valid_ = false;
};

/* Profiles whose SPS carries chroma_format_idc, the separate colour
 * plane flag and the bit depths (H.264 A.2/A.3 high profiles). Engines
 * that gate on the stream shape read the same family check. */
inline bool h264_high_family_profile(int profile_idc) {
    return profile_idc == 100 || profile_idc == 110 ||
           profile_idc == 122 || profile_idc == 244 ||
           profile_idc == 44 || profile_idc == 83 ||
           profile_idc == 86 || profile_idc == 118 ||
           profile_idc == 128 || profile_idc == 138 ||
           profile_idc == 144;
}

} // namespace parse
} // namespace ucodec

#endif
