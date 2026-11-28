// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2003 Michael Niedermayer
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 slice header parsing (E5 host layer): spec 7.3.3 syntax with
 * the FFmpeg n6.1 field semantics (h264_slice_header_parse,
 * ff_h264_parse_ref_count, ff_h264_pred_weight_table,
 * ff_h264_decode_ref_pic_list_reordering,
 * ff_h264_decode_ref_pic_marking). Frame-based (progressive) streams
 * only - field_pic_flag parses bit-exactly and is reported, the caller
 * rejects it. */
#ifndef UCODEC_SRC_PARSE_H264_SLICE_H
#define UCODEC_SRC_PARSE_H264_SLICE_H

#include "bitreader.h"
#include "h264_ps.h"

namespace ucodec {
namespace parse {

/* MMCO opcodes (spec 7.4.5 / FFmpeg enum). */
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
    /* spec slice_type enumeration for the VA slice param:
     * 0=P 1=B 2=I 3=SP 4=SI (FFmpeg ff_h264_get_slice_type values). */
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
    /* ref pic list modification ops (parsed, applied by the DPB) */
    struct RplmOp {
        int op;
        int val;
    };
    RplmOp rplm[2][32];
    int nb_rplm[2] = {0, 0};
    /* prediction weight table (VA plain form ready) */
    int luma_log2_weight_denom = 0;
    int chroma_log2_weight_denom = 0;
    int luma_weight_flag[2] = {0, 0};
    int chroma_weight_flag[2] = {0, 0};
    int16_t luma_weight[2][32] = {};
    int16_t luma_offset[2][32] = {};
    int16_t chroma_weight[2][32][2] = {};
    int16_t chroma_offset[2][32][2] = {};
    /* dec_ref_pic_marking */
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
    int qp = 26; /* init_qp + slice_qp_delta */
    int disable_deblocking_filter_idc = 0;
    int slice_alpha_c0_offset_div2 = 0;
    int slice_beta_offset_div2 = 0;
    /* slice_data_bit_offset for the VA buffer: bits from the start of
     * the slice NAL (NAL header byte included, counted AFTER emulation
     * prevention removal - libva va.h contract). */
    int slice_data_bit_offset = 0;

    bool is_i() const { return slice_type == 2 || slice_type == 4; }
    bool is_p() const { return slice_type == 0 || slice_type == 3; }
    bool is_b() const { return slice_type == 1; }
};

/* Parse one slice header. rb is positioned right after the NAL header
 * byte (over RBSP - emulation prevention already removed). Returns
 * false on malformed syntax or out-of-contract shapes (field pictures,
 * FMO leftovers). */
bool parse_slice_header(BitReader* rb, int nal_type, int nal_ref_idc,
                        const H264Pps& pps, const H264Sps& sps,
                        H264SliceHeader* out);

} // namespace parse
} // namespace ucodec

#endif
