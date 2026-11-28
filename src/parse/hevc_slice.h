// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC slice segment header parsing (E5b host layer), from ITU-T
 * Rec. H.265:
 *   7.3.6.1  slice segment header syntax
 *   7.3.6.2  long-term reference picture set syntax
 *   7.3.6.3  prediction weight table syntax
 *   7.4.7.1  slice segment header semantics
 *   8.3.1    picture order count derivation
 *
 * The session-level POC/sequence state the header parse mutates rides
 * in HevcSliceView (POC, POC-Tid0, slice index, EOS state). Dependent
 * slice segments parse and carry the dependent flag; their VA slice
 * parameters reuse the last independent segment's decoded values. */
#ifndef UCODEC_SRC_PARSE_HEVC_SLICE_H
#define UCODEC_SRC_PARSE_HEVC_SLICE_H

#include "bitreader.h"
#include "hevc_ps.h"

namespace ucodec {
namespace parse {

/* slice_type enumeration (spec order, the VA LongSliceFlags values). */
enum HevcSliceType {
    HEVC_SLICE_B = 0,
    HEVC_SLICE_P = 1,
    HEVC_SLICE_I = 2,
};

struct HevcSliceHeader {
    int first_slice_in_pic_flag = 1;
    int no_output_of_prior_pics_flag = 0;
    int pps_id = 0;
    int dependent_slice_segment_flag = 0;
    int slice_segment_addr = 0;
    int slice_type = HEVC_SLICE_I;
    int pic_output_flag = 1;
    int colour_plane_id = 0;
    int pic_order_cnt_lsb = 0;
    int short_term_ref_pic_set_sps_flag = 0;
    /* in-SS RPS (short_term_ref_pic_set_sps_flag == 0) */
    HevcStRps slice_rps;
    int short_term_ref_pic_set_size = 0; /* bits, EP-removed space */
    /* resolved view: the SPS entry when the index form is used */
    int short_term_rps_idx = -1;
    HevcLtRps long_term_rps;
    int long_term_ref_pic_set_size = 0;
    int slice_temporal_mvp_enabled_flag = 0;
    int slice_sample_adaptive_offset_flag[2] = {0, 0};
    int nb_refs[2] = {0, 0};
    int rpl_modification_flag[2] = {0, 0};
    int list_entry_lx[2][kHevcMaxRefs] = {};
    int mvd_l1_zero_flag = 0;
    int cabac_init_flag = 0;
    int collocated_list = 0; /* 0 = L0, 1 = L1 (7.4.7.1) */
    int collocated_ref_idx = 0;
    /* prediction weight table in absolute form (7.3.6.3) */
    int luma_log2_weight_denom = 0;
    int chroma_log2_weight_denom = 0;
    int16_t luma_weight_l0[kHevcMaxRefs] = {};
    int16_t luma_offset_l0[kHevcMaxRefs] = {};
    int16_t chroma_weight_l0[kHevcMaxRefs][2] = {};
    int16_t chroma_offset_l0[kHevcMaxRefs][2] = {};
    int16_t luma_weight_l1[kHevcMaxRefs] = {};
    int16_t luma_offset_l1[kHevcMaxRefs] = {};
    int16_t chroma_weight_l1[kHevcMaxRefs][2] = {};
    int16_t chroma_offset_l1[kHevcMaxRefs][2] = {};
    int max_num_merge_cand = 5;
    int slice_qp_delta = 0;
    int slice_cb_qp_offset = 0;
    int slice_cr_qp_offset = 0;
    int disable_deblocking_filter_flag = 0;
    int beta_offset = 0;
    int tc_offset = 0;
    int slice_loop_filter_across_slices_enabled_flag = 0;
    int num_entry_point_offsets = 0;
    int slice_data_byte_offset = 0; /* VA contract: NAL-header-inclusive
                                       byte offset after EP removal, with
                                       the 7.3.6.1 byte_alignment() bit */
    int slice_qp = 26;
    /* dependent segments inherit the last independent segment's
     * decoded values; the adapter persists that header */

    bool is_i() const { return slice_type == HEVC_SLICE_I; }
    bool is_p() const { return slice_type == HEVC_SLICE_P; }
    bool is_b() const { return slice_type == HEVC_SLICE_B; }
};

/* Session-level state the header parse reads/writes (shared by the
 * adapter and the DPB). The sequence counter is DPB-owned (the adapter
 * bumps it on IDR/BLA first slices); the parse owns the POC state. */
struct HevcSliceView {
    int nal_type = 0;
    int temporal_id = 0;
    int last_eos = 0;
    int poc = 0;      /* in/out: current picture POC */
    int poc_tid0 = 0; /* in/out: POC MSB seed (spec 8.3.1) */
    int slice_idx = 0; /* in/out: independent segments only */
};

enum class HevcSliceResult {
    Ok,   /* parse succeeded; the caller proceeds */
    Skip, /* duplicate first-slice marker: skip this NAL without
             corrupting session state */
    Fail, /* malformed or out-of-contract */
};

/* Parse one slice segment header. rb sits at the first NAL header
 * byte over RBSP (EP removed); the 2-byte NAL header is parsed first
 * and the byte offset accounts for it. view carries the session state
 * (POC, sequence counter); pps/sps must be resolved by the caller
 * (sh.pps_id probe first). */
HevcSliceResult parse_slice_header(BitReader* rb, const HevcPps& pps,
                                   const HevcSps& sps, HevcSliceView* view,
                                   HevcSliceHeader* out);

} // namespace parse
} // namespace ucodec

#endif
