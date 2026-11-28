// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 slice header parsing (E5 host layer), from ITU-T Rec. H.264:
 *   7.3.3    slice header syntax
 *   7.3.3.1  reference picture list modification
 *   7.3.3.2  prediction weight table
 *   7.3.3.3  decoded reference picture marking
 *   7.4.3    slice header semantics
 *
 * Frame-based (progressive) streams only: field_pic_flag is parsed
 * bit-exactly and reported, and the caller rejects field pictures.
 * The slice data itself is handed to the hardware untouched. */
#ifndef UCODEC_SRC_PARSE_H264_SLICE_H
#define UCODEC_SRC_PARSE_H264_SLICE_H

#include "bitreader.h"
#include "h264_ps.h"

namespace ucodec {
namespace parse {

/* Decoded reference picture marking operations (7.4.3.3, Table 7-9). */
enum H264MmcoOp {
    H264_MMCO_END = 0,
    H264_MMCO_SHORT2UNUSED = 1,
    H264_MMCO_LONG2UNUSED = 2,
    H264_MMCO_SHORT2LONG = 3,
    H264_MMCO_SET_MAX_LONG = 4,
    H264_MMCO_RESET = 5,
    H264_MMCO_LONG = 6,
};

struct H264SliceHeader {
    int nal_type = 0; /* 5 = IDR */
    int nal_ref_idc = 0;
    int first_mb_in_slice = 0;
    /* slice_type normalized to Table 7-6 without the "all slices" offset:
     * 0=P 1=B 2=I 3=SP 4=SI (the VA slice-parameter values). */
    int slice_type = 2;
    int pps_id = 0;
    int frame_num = 0;
    int picture_structure = 3; /* 3 = frame (1/2 = top/bottom field) */
    int idr_pic_id = 0;
    int poc_lsb = 0;
    int delta_poc_bottom = 0;
    int delta_poc[2] = {0, 0};
    int redundant_pic_count = 0;
    int direct_spatial_mv_pred = 0;
    int ref_count[2] = {1, 1};
    int list_count = 0;
    /* reference picture list modification operations (7.3.3.1) */
    struct RplmOp {
        int op;
        int val;
    };
    RplmOp rplm[2][32];
    int nb_rplm[2] = {0, 0};
    /* prediction weight table in plain (absolute) form (7.3.3.2) */
    int luma_log2_weight_denom = 0;
    int chroma_log2_weight_denom = 0;
    int luma_weight_flag[2] = {0, 0};
    int chroma_weight_flag[2] = {0, 0};
    int16_t luma_weight[2][32] = {};
    int16_t luma_offset[2][32] = {};
    int16_t chroma_weight[2][32][2] = {};
    int16_t chroma_offset[2][32][2] = {};
    /* dec_ref_pic_marking (7.3.3.3) */
    bool explicit_ref_marking = false; /* adaptive flag / IDR */
    int nb_mmco = 0;
    struct Mmco {
        int op;
        int short_pic_num;
        int long_arg;
    };
    Mmco mmco[32];
    bool idr_flag = false;
    bool idr_long_term = false; /* IDR long_term_reference_flag */
    int cabac_init_idc = 0;
    int qp = 26; /* pic_init_qp_minus26 + 26 + slice_qp_delta */
    int disable_deblocking_filter_idc = 0;
    int slice_alpha_c0_offset_div2 = 0;
    int slice_beta_offset_div2 = 0;
    /* slice_data_bit_offset for the VA buffer: bits from the start of
     * the slice NAL (NAL header byte included, counted after emulation
     * prevention removal - the libva va.h contract). */
    int slice_data_bit_offset = 0;

    bool is_i() const { return slice_type == 2 || slice_type == 4; }
    bool is_p() const { return slice_type == 0 || slice_type == 3; }
    bool is_b() const { return slice_type == 1; }
};

/* Parse one slice header. rb is positioned after the NAL header byte
 * over the RBSP (emulation prevention already removed). false =
 * malformed syntax or an out-of-contract shape (field pictures). */
bool parse_slice_header(BitReader* rb, int nal_type, int nal_ref_idc,
                        const H264Pps& pps, const H264Sps& sps,
                        H264SliceHeader* out);

} // namespace parse
} // namespace ucodec

#endif
