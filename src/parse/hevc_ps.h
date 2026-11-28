// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2012-2013 Guillaume Martres
// SPDX-FileCopyrightText: 2012-2013 Mickael Raulet
// SPDX-FileCopyrightText: 2012-2013 Gildas Cocherel
// SPDX-FileCopyrightText: 2013 Vittorio Giovara
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC sequence/picture parameter set parsing (E5b host layer). A
 * faithful port of the FFmpeg n6.1 hevc_ps.c semantics (reference
 * sources staged at ~/work/e5-refs/hevc): VPS validation, SPS/PPS full
 * syntax (profile/tier/level, short/long-term reference pic sets,
 * scaling lists with the spec defaults, tiles with the uniform-spacing
 * inference), and the POC derivation (ff_hevc_compute_poc). The host
 * parses every profile the bitstream can carry and records the shape;
 * the VA session gate (va_dec_hevc) rejects anything outside the
 * 8-bit 4:2:0 progressive contract so the chain hands the stream to
 * the wrapper. */
#ifndef UCODEC_SRC_PARSE_HEVC_PS_H
#define UCODEC_SRC_PARSE_HEVC_PS_H

#include <cstdint>
#include <cstring>

#include "bitreader.h"

namespace ucodec {
namespace parse {

/* FFmpeg hevc.h constant shapes. */
constexpr int kHevcMaxSpsCount = 16;
constexpr int kHevcMaxPpsCount = 64;
constexpr int kHevcMaxRefs = 16;        /* HEVC_MAX_DPB_SIZE */
constexpr int kHevcMaxStRps = 64;       /* HEVC_MAX_SHORT_TERM_REF_PIC_SETS */
constexpr int kHevcMaxLtPics = 32;      /* HEVC_MAX_LONG_TERM_REF_PICS */
constexpr int kHevcMaxSubLayers = 7;    /* HEVC_MAX_SUB_LAYERS */
constexpr int kHevcMaxLog2CtbSize = 6;  /* HEVC_MAX_LOG2_CTB_SIZE */

/* NAL unit types (spec Table 7-1). */
enum HevcNalType {
    HEVC_NAL_TRAIL_N = 0,
    HEVC_NAL_TRAIL_R = 1,
    HEVC_NAL_TSA_N = 2,
    HEVC_NAL_TSA_R = 3,
    HEVC_NAL_STSA_N = 4,
    HEVC_NAL_STSA_R = 5,
    HEVC_NAL_RADL_N = 6,
    HEVC_NAL_RADL_R = 7,
    HEVC_NAL_RASL_N = 8,
    HEVC_NAL_RASL_R = 9,
    HEVC_NAL_BLA_W_LP = 16,
    HEVC_NAL_BLA_W_RADL = 17,
    HEVC_NAL_BLA_N_LP = 18,
    HEVC_NAL_IDR_W_RADL = 19,
    HEVC_NAL_IDR_N_LP = 20,
    HEVC_NAL_CRA_NUT = 21,
    HEVC_NAL_RSV_IRAP_VCL23 = 22, /* IS_IRAP upper bound (FFmpeg) */
    HEVC_NAL_AUD = 35,
    HEVC_NAL_EOS_NUT = 36,
    HEVC_NAL_EOB_NUT = 37,
    HEVC_NAL_FD_NUT = 38,
    HEVC_NAL_VPS = 32,
    HEVC_NAL_SPS = 33,
    HEVC_NAL_PPS = 34,
    HEVC_NAL_SEI_PREFIX = 39,
    HEVC_NAL_SEI_SUFFIX = 40,
};

inline bool hevc_is_irap(int t) {
    return t >= HEVC_NAL_BLA_W_LP && t <= HEVC_NAL_RSV_IRAP_VCL23;
}
inline bool hevc_is_idr(int t) {
    return t == HEVC_NAL_IDR_W_RADL || t == HEVC_NAL_IDR_N_LP;
}
inline bool hevc_is_bla(int t) {
    return t >= HEVC_NAL_BLA_W_LP && t <= HEVC_NAL_BLA_N_LP;
}

/* Parsed NAL header (2 bytes). */
struct HevcNalHeader {
    int forbidden_zero = 0;
    int type = 0;
    int layer_id = 0;
    int temporal_id_plus1 = 0;
    int temporal_id() const { return temporal_id_plus1 - 1; }
};

/* Parse the 2-byte NAL unit header (rb positioned at the first NAL
 * header byte, over RBSP). Returns false on malformed values. */
bool parse_hevc_nal_header(BitReader* rb, HevcNalHeader* out);

/* Profile/tier/level: the subset the host layer acts on. The sub-layer
 * continuation payload (max_sub_layers > 1) is bit-skipped in the
 * exact FFmpeg order by the parse; max_sub_layers lives on the SPS. */
struct HevcPtl {
    int profile_space = 0;
    int tier_flag = 0;
    int profile_idc = 0;
    int level_idc = 30;
    int progressive_source_flag = 0;
    int interlaced_source_flag = 0;
};

/* Short-term reference pic set (FFmpeg ShortTermRPS). */
struct HevcStRps {
    int rps_predict = 0;
    unsigned delta_idx = 0; /* only in slice-header predicted form */
    int delta_rps_sign = 0;
    unsigned abs_delta_rps = 0;
    int rps_idx_num_delta_pocs = 0;
    int num_negative_pics = 0;
    int num_delta_pocs = 0;
    int32_t delta_poc[32] = {};
    uint8_t used[32] = {};
};

/* Long-term reference pic set (FFmpeg LongTermRPS): poc[] is absolute
 * once poc_msb_present adjusted (FFmpeg folds the MSB in at parse). */
struct HevcLtRps {
    int nb_refs = 0;
    int poc[32] = {};
    uint8_t poc_msb_present[32] = {};
    uint8_t used[32] = {};
};

struct HevcWindow {
    unsigned left = 0, right = 0, top = 0, bottom = 0;
};

struct HevcScalingList {
    uint8_t sl[4][6][64];
    uint8_t sl_dc[2][6];
    /* spec defaults (FFmpeg set_default_scaling_list_data) */
    void set_defaults();
};

struct HevcSps {
    int vps_id = 0;
    int max_sub_layers = 1;
    int temporal_id_nesting_flag = 0;
    HevcPtl ptl;
    int sps_id = 0;
    int chroma_format_idc = 1;
    int separate_colour_plane_flag = 0;
    int width = 0;  /* coded (luma samples) */
    int height = 0;
    HevcWindow pic_conf_win;
    HevcWindow output_window;
    int bit_depth = 8;
    int bit_depth_chroma = 8;
    int log2_max_poc_lsb = 4;
    /* per temporal layer (FFmpeg temporal_layer[]) */
    int max_dec_pic_buffering[kHevcMaxSubLayers] = {};
    int num_reorder_pics[kHevcMaxSubLayers] = {};
    int log2_min_cb_size = 8;
    int log2_diff_max_min_coding_block_size = 0;
    int log2_min_tb_size = 2;
    int log2_diff_max_min_transform_block_size = 0;
    int log2_max_trafo_size = 4;
    int max_transform_hierarchy_depth_inter = 0;
    int max_transform_hierarchy_depth_intra = 0;
    int scaling_list_enable_flag = 0;
    HevcScalingList scaling_list;
    int amp_enabled_flag = 0;
    int sao_enabled = 0;
    /* pcm: parsed for bit positioning; the session contract rejects
     * pcm streams before the VA session materializes */
    int pcm_enabled_flag = 0;
    int pcm_bit_depth = 8;
    int pcm_bit_depth_chroma = 8;
    int pcm_log2_min_cb_size = 8;
    int pcm_log2_diff_max_min = 0;
    int pcm_loop_filter_disable_flag = 0;
    int nb_st_rps = 0;
    HevcStRps st_rps[kHevcMaxStRps];
    int long_term_ref_pics_present_flag = 0;
    int num_long_term_ref_pics_sps = 0;
    int lt_ref_pic_poc_lsb_sps[kHevcMaxLtPics] = {};
    uint8_t used_by_curr_pic_lt_sps_flag[kHevcMaxLtPics] = {};
    int sps_temporal_mvp_enabled_flag = 0;
    int sps_strong_intra_smoothing_enable_flag = 0;
    /* extension markers: the session contract rejects these shapes */
    int sps_extension_present_flag = 0;
    int sps_range_extension_flag = 0;
    int sps_scc_extension_flag = 0;
    int sps_multilayer_extension_flag = 0;
    int sps_3d_extension_flag = 0;
    int sps_curr_pic_ref_enabled_flag = 0; /* scc payload, recorded */
    /* inferred */
    int log2_ctb_size = 4;
    int ctb_width = 0;
    int ctb_height = 0;
    int ctb_size = 0; /* count */
    int qp_bd_offset = 0;
    /* VUI colour description (P1-6), raw H.273 code points. Defaults are
     * the values an absent video_signal_type block implies. */
    int video_signal_type_present = 0;
    int video_format = 5; /* unspecified */
    int video_full_range_flag = 0;
    int colour_description_present = 0;
    int colour_primaries = 2;
    int transfer_characteristics = 2;
    int matrix_coefficients = 2;

    int display_width() const {
        return width - static_cast<int>(output_window.left) -
               static_cast<int>(output_window.right);
    }
    int display_height() const {
        return height - static_cast<int>(output_window.top) -
               static_cast<int>(output_window.bottom);
    }
    /* Value-initialization zeroed the padding, so field-wise writes
     * keep memcmp deterministic (the FFmpeg dedup shape). */
    bool same_as(const HevcSps& o) const {
        return std::memcmp(this, &o, sizeof(HevcSps)) == 0;
    }
};

struct HevcPps {
    int pps_id = 0;
    int sps_id = 0;
    int dependent_slice_segments_enabled_flag = 0;
    int output_flag_present_flag = 0;
    int num_extra_slice_header_bits = 0;
    int sign_data_hiding_flag = 0;
    int cabac_init_present_flag = 0;
    int num_ref_idx_l0_default_active = 1;
    int num_ref_idx_l1_default_active = 1;
    int pic_init_qp_minus26 = 0;
    int constrained_intra_pred_flag = 0;
    int transform_skip_enabled_flag = 0;
    int cu_qp_delta_enabled_flag = 0;
    int diff_cu_qp_delta_depth = 0;
    int cb_qp_offset = 0;
    int cr_qp_offset = 0;
    int pic_slice_level_chroma_qp_offsets_present_flag = 0;
    int weighted_pred_flag = 0;
    int weighted_bipred_flag = 0;
    int transquant_bypass_enable_flag = 0;
    int tiles_enabled_flag = 0;
    int entropy_coding_sync_enabled_flag = 0;
    int num_tile_columns = 1;
    int num_tile_rows = 1;
    int column_width[20] = {};
    int row_height[22] = {};
    int uniform_spacing_flag = 1;
    int loop_filter_across_tiles_enabled_flag = 1;
    int seq_loop_filter_across_slices_enabled_flag = 0;
    int deblocking_filter_control_present_flag = 0;
    int deblocking_filter_override_enabled_flag = 0;
    int disable_dbf = 0;
    int beta_offset = 0;
    int tc_offset = 0;
    int scaling_list_data_present_flag = 0;
    HevcScalingList scaling_list;
    int lists_modification_present_flag = 0;
    int log2_parallel_merge_level = 2;
    int slice_header_extension_present_flag = 0;
    int pps_extension_present_flag = 0;
    int pps_range_extensions_flag = 0;
    int pps_scc_extension_flag = 0;
    int pps_multilayer_extension_flag = 0;
    int pps_3d_extension_flag = 0;
    /* PPS SCC extension payload (FFmpeg pps_scc_extension): the VA
     * contract carries none of it, but the flags describe what the
     * slice data may use - the session gate reads curr_pic_ref. */
    int pps_curr_pic_ref_enabled_flag = 0;
    int pps_slice_act_qp_offsets_present_flag = 0;
    int pps_num_palette_predictor_initializers = 0;
    /* PPS multilayer extension payload (FFmpeg
     * pps_multilayer_extension): recorded, not consumed - the poc
     * reset bit is stream-facing, the rest is layer-scaling shape. */
    int poc_reset_info_present_flag = 0;
    int pps_infer_scaling_list_flag = 0;
    int num_ref_loc_offsets = 0;
    int colour_mapping_enabled_flag = 0;
    /* colour mapping table shape (position-only, FFmpeg mirrors) */
    int cm_y_part_num_log2 = 0;
    int cm_octant_depth = 0;
    int cm_res_quant_bits = 0;
    int cm_delta_flc_bits = 0;
    int luma_bit_depth_cm_input = 8;
    int luma_bit_depth_cm_output = 8;
    /* PPS 3d extension: depth-layer lookup table shape, position only */
    int pps_3d_dlts_present_flag = 0;
    int pps_depth_layers_minus1 = 0;
};

/* Parse one short-term ref pic set. is_slice_header=1 enables the
 * slice-header predicted form (delta_idx). */
bool parse_short_term_rps(BitReader* rb, HevcStRps* rps, const HevcSps& sps,
                          int is_slice_header);

/* Parse the slice-header long-term RPS (uses the current POC for MSB
 * folding, exactly like FFmpeg decode_lt_rps). */
bool parse_long_term_rps(BitReader* rb, const HevcSps& sps, int cur_poc,
                         int cur_poc_lsb, HevcLtRps* rps);

/* spec 8.3.2 POC derivation (FFmpeg ff_hevc_compute_poc). */
int hevc_compute_poc(const HevcSps& sps, int poc_tid0, int poc_lsb,
                     int nal_unit_type);

/* Error kind of the last failed put_* (the conformance gate separates
 * contract exclusions from syntax bugs). */
enum class HevcPsError {
    None,
    Syntax,   /* malformed bitstream */
    Contract, /* decodable shape outside the direct contract */
};

/* Parameter set store: mirrors FFmpeg HEVCParamSets. VPS entries carry
 * validity only (the host layer consumes no VPS payload; the SPS parse
 * requires its VPS to be present, exactly like FFmpeg). */
class HevcParamSets {
public:
    /* Returns false on rejection; error_kind() says why. */
    bool put_vps(BitReader* rb);
    bool put_sps(BitReader* rb);
    bool put_pps(BitReader* rb);

    bool vps_valid(int id) const {
        return id >= 0 && id < kHevcMaxSpsCount && vps_valid_[id];
    }
    /* vps_max_layers (FFmpeg HEVCVPS.vps_max_layers): the PPS
     * multilayer extension validates against it. */
    int vps_max_layers(int id) const {
        return id >= 0 && id < kHevcMaxSpsCount ? vps_max_layers_[id] : 0;
    }
    const HevcSps* sps(int id) const {
        return id >= 0 && id < kHevcMaxSpsCount && sps_valid_[id]
                   ? &sps_[id]
                   : nullptr;
    }
    const HevcPps* pps(int id) const {
        return id >= 0 && id < kHevcMaxPpsCount && pps_valid_[id]
                   ? &pps_[id]
                   : nullptr;
    }
    /* The SPS of the most recent successful put_sps (P1-6 colour
     * tracker; nullptr when the last put_sps failed). */
    const HevcSps* last_sps() const {
        return last_sps_valid_ ? &sps_[last_sps_id_] : nullptr;
    }
    void reset() {
        for (bool& v : vps_valid_) v = false;
        for (bool& v : sps_valid_) v = false;
        for (bool& v : pps_valid_) v = false;
        last_sps_valid_ = false;
        err_ = HevcPsError::None;
    }
    HevcPsError error_kind() const { return err_; }

private:
    /* remove_sps shape: a new SPS drops the PPSes that reference it. */
    void remove_sps_dependent_pps(int sps_id) {
        for (int i = 0; i < kHevcMaxPpsCount; ++i)
            if (pps_valid_[i] && pps_[i].sps_id == sps_id)
                pps_valid_[i] = false;
    }

    HevcSps sps_[kHevcMaxSpsCount];
    HevcPps pps_[kHevcMaxPpsCount];
    int vps_max_layers_[kHevcMaxSpsCount] = {};
    bool vps_valid_[kHevcMaxSpsCount] = {};
    bool sps_valid_[kHevcMaxSpsCount] = {};
    bool pps_valid_[kHevcMaxPpsCount] = {};
    int last_sps_id_ = 0;
    bool last_sps_valid_ = false;
    HevcPsError err_ = HevcPsError::None;
};

} // namespace parse
} // namespace ucodec

#endif
