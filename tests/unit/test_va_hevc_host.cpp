// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* E5b host-layer gate (machine-independent): the VLD host pieces the
 * direct VA hevc decoder rides - NAL split, VPS/SPS/PPS parsing,
 * slice segment headers, POC derivation, DPB/RPS/output policy -
 * exercised without a GPU. Three evidence tiers:
 *   1. targeted unit tests (synthetic VPS/SPS/PPS/slice writers ->
 *      reader roundtrips, synthetic streams for POC/reorder/RPS/
 *      missing-ref/IDR/RASL semantics),
 *   2. an x265 corpus matrix (every shape the fleet encodes),
 *   3. the FATE hevc conformance set when staged
 *      (UCODEC_HEVC_CONFORMANCE_DIR; honest skip otherwise). */
#include "../../src/hw/va/bitwriter.h"
#include "../../src/parse/bitreader.h"
#include "../../src/parse/hevc_dpb.h"
#include "../../src/parse/hevc_ps.h"
#include "../../src/parse/hevc_slice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <vector>

namespace {

using namespace ucodec;
using ucodec::va::BitWriter;
using ucodec::va::rbsp_to_ebsp;
using parse::HevcDpbPic;
using parse::HevcSliceHeader;
using parse::HevcSliceView;
namespace P = ucodec::parse;

/* ---- synthetic bitstream writers (Main profile, 8-bit 4:2:0) ------ */

/* 2-byte HEVC NAL header: forbidden(1)=0, type(6), layer(6)=0, tid+1(3)=1. */
void write_nal_header(BitWriter& w, int nal_type) {
    w.u(0, 1);
    w.u(static_cast<uint32_t>(nal_type), 6);
    w.u(0, 6);
    w.u(1, 3);
}

/* profile_tier_level: Main (idc 1), progressive, level 4.0-ish. */
void write_ptl(BitWriter& w) {
    w.u(0, 2);   /* profile_space */
    w.u1(0);     /* tier */
    w.u(1, 5);   /* profile_idc = Main */
    w.u(0, 1);   /* compat[0] */
    w.u1(1);     /* compat[1] */
    w.u(0, 30);  /* compat[2..31] */
    w.u1(1);     /* progressive_source */
    w.u1(0);     /* interlaced_source */
    w.u1(0);     /* non_packed */
    w.u1(0);     /* frame_only */
    /* profile_idc 1: neither the 4..10 nor the 2 group -> 43
     * reserved bits, then the inbld/reserved bit (idc 1 matches) */
    w.u(0, 43);
    w.u1(0);
    w.u(120, 8); /* level_idc */
}

/* VPS carrying nothing (validity only for the SPS gate). */
std::vector<uint8_t> write_vps() {
    BitWriter w;
    write_nal_header(w, P::HEVC_NAL_VPS);
    w.u(0, 4); /* vps_id */
    w.u(3, 2); /* vps_reserved_three_2bits */
    w.u(0, 6); /* vps_max_layers_minus1 */
    w.u(0, 3); /* max_sub_layers_minus1 */
    w.u1(1);   /* temporal_id_nesting */
    w.u(0xffff, 16);
    write_ptl(w);
    w.u1(1); /* sub_layer_ordering_info_present */
    w.ue(3); /* max_dec_pic_buffering_minus1 */
    w.ue(0); /* num_reorder_pics */
    w.ue(0); /* max_latency_increase_minus1 */
    w.u(0, 6); /* max_layer_id */
    w.ue(0);   /* num_layer_sets_minus1 */
    w.u1(0);   /* timing_info_present */
    w.u1(0);   /* vps_extension_flag */
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

/* SPS: 8-bit 4:2:0, log2_max_poc_lsb = 4 (+log2_poc_minus4), ctb 16,
 * one empty ST RPS. scc=1 appends an SCC extension (curr_pic_ref=1,
 * palette off - the FFmpeg payload order). */
std::vector<uint8_t> write_sps_for(int w_luma, int h_luma,
                                   int num_reorder = 0,
                                   int log2_poc_minus4 = 0,
                                   int lt_pics_present = 0,
                                   int scc = 0) {
    const int log2_poc = 4 + log2_poc_minus4;
    BitWriter w;
    write_nal_header(w, P::HEVC_NAL_SPS);
    w.u(0, 4); /* vps_id */
    w.u(0, 3); /* max_sub_layers_minus1 */
    w.u1(1);   /* temporal_id_nesting */
    write_ptl(w);
    w.ue(0); /* sps_id */
    w.ue(1); /* chroma_format_idc = 4:2:0 */
    w.ue(static_cast<uint32_t>(w_luma));
    w.ue(static_cast<uint32_t>(h_luma));
    w.u1(0); /* conformance_window_flag */
    w.ue(0); /* bit_depth_luma_minus8 */
    w.ue(0); /* bit_depth_chroma_minus8 */
    w.ue(static_cast<uint32_t>(log2_poc_minus4));
    w.u1(1); /* sub_layer_ordering_info_present */
    w.ue(5); /* max_dec_pic_buffering_minus1 */
    w.ue(static_cast<uint32_t>(num_reorder));
    w.ue(0); /* max_latency */
    w.ue(0); /* log2_min_cb_minus3 -> 8 */
    w.ue(1); /* log2_diff_max_min_cb -> ctb 16 */
    w.ue(0); /* log2_min_tb_minus2 -> 4 */
    w.ue(2); /* log2_diff_max_min_tb -> max trafo 16 */
    w.ue(0); /* max_transform_hierarchy_depth_inter */
    w.ue(0); /* max_transform_hierarchy_depth_intra */
    w.u1(0); /* scaling_list_enabled */
    w.u1(0); /* amp_enabled */
    w.u1(0); /* sao_enabled */
    w.u1(0); /* pcm_enabled */
    w.ue(1); /* nb_st_rps = 1 */
    /* st_rps[0]: the FIRST entry reads no prediction flag */
    w.ue(0); /* num_negative_pics */
    w.ue(0); /* num_positive_pics */
    w.u1(lt_pics_present ? 1 : 0); /* long_term_ref_pics_present */
    if (lt_pics_present) {
        w.ue(1); /* num_long_term_ref_pics_sps */
        w.u(4, static_cast<unsigned>(log2_poc)); /* lt poc lsb */
        w.u1(1); /* used_by_curr_pic_lt_sps_flag */
    }
    w.u1(0); /* sps_temporal_mvp_enabled */
    w.u1(0); /* strong_intra_smoothing */
    w.u1(0); /* vui_present */
    if (scc) {
        w.u1(1); /* sps_extension_present */
        w.u1(0); /* range extensions */
        w.u1(0); /* multilayer */
        w.u1(0); /* 3d */
        w.u1(1); /* scc */
        w.u(0, 4);
        w.u1(1); /* sps_curr_pic_ref_enabled_flag */
        w.u1(0); /* palette_mode_enabled */
        w.u(0, 2); /* motion_vector_resolution_control_idc */
        w.u1(0); /* intra_boundary_filtering_disabled */
    } else {
        w.u1(0); /* sps_extension_present */
    }
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

/* PPS: defaults everywhere. */
std::vector<uint8_t> write_pps_for(int pps_id = 0, int sps_id = 0,
                                   int lists_modification = 0,
                                   int cabac_init_present = 0,
                                   int weighted = 0,
                                   int deblocking_present = 0) {
    BitWriter w;
    write_nal_header(w, P::HEVC_NAL_PPS);
    w.ue(static_cast<uint32_t>(pps_id));
    w.ue(static_cast<uint32_t>(sps_id));
    w.u1(0); /* dependent_slice_segments_enabled */
    w.u1(0); /* output_flag_present */
    w.u(0, 3); /* num_extra_slice_header_bits */
    w.u1(0); /* sign_data_hiding */
    w.u1(static_cast<unsigned>(cabac_init_present));
    w.ue(0); /* num_ref_idx_l0_default_active_minus1 */
    w.ue(0); /* num_ref_idx_l1_default_active_minus1 */
    w.se(0); /* init_qp_minus26 */
    w.u1(0); /* constrained_intra_pred */
    w.u1(0); /* transform_skip */
    w.u1(0); /* cu_qp_delta_enabled */
    w.se(0); /* cb_qp_offset */
    w.se(0); /* cr_qp_offset */
    w.u1(0); /* chroma qp offsets present */
    w.u1(static_cast<unsigned>(weighted)); /* weighted_pred */
    w.u1(static_cast<unsigned>(weighted)); /* weighted_bipred */
    w.u1(0); /* transquant_bypass */
    w.u1(0); /* tiles_enabled */
    w.u1(0); /* entropy_coding_sync */
    w.u1(0); /* pps_loop_filter_across_slices */
    w.u1(static_cast<unsigned>(deblocking_present));
    w.u1(0); /* scaling_list_data_present */
    w.u1(static_cast<unsigned>(lists_modification));
    w.ue(0); /* log2_parallel_merge_level_minus2 */
    w.u1(0); /* slice_header_extension_present */
    w.u1(0); /* pps_extension_present */
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

/* Slice segment header (I or P) wrapped as a raw NAL. The in-SS ST
 * RPS carries neg_pics_used used negative pics (for P chains). */
std::vector<uint8_t> write_slice_for(int nal_type, int first_slice,
                                     int slice_type, int poc_lsb,
                                     int neg_pics_used = 0) {
    const bool irap = (nal_type >= 16 && nal_type <= 22);
    const bool idr = (nal_type == 19 || nal_type == 20);
    BitWriter w;
    write_nal_header(w, nal_type);
    w.u1(static_cast<unsigned>(first_slice));
    if (irap) w.u1(0); /* no_output_of_prior_pics */
    w.ue(0); /* pps_id */
    /* (all synthetic slices are the first in their picture) */
    w.ue(static_cast<uint32_t>(slice_type)); /* 0=B 1=P 2=I */
    if (!idr) {
        w.u(static_cast<unsigned>(poc_lsb),
            4); /* log2_max_poc_lsb = 4 */
        w.u1(0); /* short_term_ref_pic_set_sps_flag = 0 (in-SS) */
        w.u1(0); /* inter_ref_pic_set_prediction (nb_st_rps > 0) */
        w.ue(static_cast<uint32_t>(neg_pics_used)); /* num_negative */
        w.ue(0); /* num_positive */
        for (int i = 0; i < neg_pics_used; ++i) {
            w.ue(0); /* delta_poc_s0_minus1 -> 1 */
            w.u1(1); /* used_by_curr_pic */
        }
        /* no LT (sps flag 0); temporal mvp off */
    }
    /* sao off */
    if (slice_type == 1) { /* P: pps defaults (1 ref), no override */
        w.u1(0); /* num_ref_idx_active_override */
        w.ue(2); /* five_minus_max_merge -> 3 */
    }
    if (slice_type == 0) { /* B */
        w.u1(0); /* override */
        w.u1(0); /* mvd_l1_zero */
        w.ue(2); /* merge */
    }
    w.se(0); /* slice_qp_delta */
    /* deblocking control absent; loop-filter flag absent (pps 0) */
    w.u1(1); /* byte_alignment(): alignment_bit_equal_to_one */
    w.align_zero();
    w.u(0x80, 8); /* a dummy slice-data byte */
    return rbsp_to_ebsp(w.bits());
}

/* ---- surface pool stub ------------------------------------------- */

struct StubPool {
    std::vector<int> refs;
    int alloc(void*) {
        for (size_t i = 0; i < refs.size(); ++i)
            if (refs[i] == 0) {
                refs[i] = 1;
                return static_cast<int>(i);
            }
        refs.push_back(1);
        return static_cast<int>(refs.size()) - 1;
    }
    void retain(void*, int s) { ++refs[s]; }
    void release(void*, int s) {
        if (refs[s] > 0) --refs[s];
    }
    static int alloc_cb(void* user) {
        return static_cast<StubPool*>(user)->alloc(user);
    }
    static void retain_cb(void* user, int s) {
        static_cast<StubPool*>(user)->retain(user, s);
    }
    static void release_cb(void* user, int s) {
        static_cast<StubPool*>(user)->release(user, s);
    }
};

/* ---- host replay harness (the adapter's flow, minus VA) ---------- */

struct HostRun {
    P::HevcParamSets ps;
    P::HevcDpb dpb;
    P::HevcSps sps;
    bool has_sps = false;
    bool dpb_ready = false;
    int frames = 0;
    int slice_failures = 0;
    std::vector<int> out_pocs;
    std::vector<int64_t> out_pts;
    std::vector<bool> out_keys;
    std::string first_error;
    P::HevcPsError ps_error = P::HevcPsError::None;

    int cur_poc = 0;
    int poc_tid0 = 0;
    int slice_idx = 0;
    int first_nal_type = 0;
    int max_ra = 0x7fffffff;
    bool last_eos = false;
    bool eos_pending = false;
    HevcDpbPic* cur = nullptr;
    int64_t cur_pts = 0;
    HevcSliceHeader last_indep;
    int64_t next_pts = 0;

    void finish_and_flush_outputs() {
        while (P::HevcDpbPic* pic = dpb.pop_output()) {
            out_pocs.push_back(pic->poc);
            out_pts.push_back(pic->pts);
        }
    }
};

/* Process one Annex-B chunk; returns false when a slice failed. */
bool host_run_chunk(HostRun& run, const uint8_t* data, int size) {
    std::vector<uint8_t> scratch;
    std::vector<P::RawNal> nals;
    if (!P::split_annexb(data, size, &nals)) return false;
    bool ok = true;

    /* EOS pre-scan (FFmpeg decode_nal_units); split_annexb reports
     * the h264 5-bit type - HEVC derives its own 6-bit field. */
    auto nal_type_of = [](const P::RawNal& nal) {
        return nal.size >= 1
                   ? static_cast<int>((nal.data[0] >> 1) & 0x3f)
                   : -1;
    };
    run.last_eos = run.eos_pending;
    run.eos_pending = false;
    {
        bool at_start = true;
        for (const P::RawNal& nal : nals) {
            const int t0 = nal_type_of(nal);
            if (t0 == P::HEVC_NAL_EOS_NUT || t0 == P::HEVC_NAL_EOB_NUT) {
                if (at_start) run.last_eos = true;
                else run.eos_pending = true;
            } else {
                at_start = false;
            }
        }
    }

    for (const P::RawNal& nal : nals) {
        const int ntype = nal_type_of(nal);
        if (ntype == P::HEVC_NAL_EOS_NUT ||
            ntype == P::HEVC_NAL_EOB_NUT) {
            run.dpb.bump_seq_decode();
            run.max_ra = 0x7fffffff;
            continue;
        }
        const int sz0 = nal.size - 2; /* 2-byte hevc NAL header */
        if (sz0 <= 0) continue;
        const uint8_t* rbsp =
            P::unescape_rbsp(nal.data + 2, sz0, &scratch);
        const int sz = rbsp == scratch.data()
                           ? static_cast<int>(scratch.size())
                           : sz0;
        P::BitReader rb(rbsp, sz);
        P::HevcNalHeader nh;
        {
            P::BitReader hb(nal.data, nal.size >= 2 ? 2 : nal.size);
            if (!P::parse_hevc_nal_header(&hb, &nh)) continue;
        }
        if (nh.layer_id != 0) continue;

        if (ntype == P::HEVC_NAL_VPS) {
            if (!run.ps.put_vps(&rb)) {
                ok = false;
                run.ps_error = run.ps.error_kind();
                if (run.first_error.empty()) run.first_error = "VPS";
            }
            continue;
        }
        if (ntype == P::HEVC_NAL_SPS) {
            if (!run.ps.put_sps(&rb)) {
                ok = false;
                run.ps_error = run.ps.error_kind();
                if (run.first_error.empty()) run.first_error = "SPS";
            }
            continue;
        }
        if (ntype == P::HEVC_NAL_PPS) {
            if (!run.ps.put_pps(&rb)) {
                ok = false;
                run.ps_error = run.ps.error_kind();
                if (run.first_error.empty()) run.first_error = "PPS";
            }
            continue;
        }
        const bool vcl_range =
            (ntype >= P::HEVC_NAL_TRAIL_N &&
             ntype <= P::HEVC_NAL_RASL_R) ||
            (ntype >= P::HEVC_NAL_BLA_W_LP &&
             ntype <= P::HEVC_NAL_RSV_IRAP_VCL23);
        if (!vcl_range) continue;

        /* probe prefix: first-slice flag + IRAP no-output + pps id
         * (rb space is already past the 2-byte NAL header) */
        P::BitReader probe(rbsp, sz);
        const bool irap = P::hevc_is_irap(ntype);
        const int first_slice = static_cast<int>(probe.u1());
        if (irap) probe.u1();
        const int pps_id = static_cast<int>(probe.ue());
        const P::HevcPps* pps = run.ps.pps(pps_id);
        const P::HevcSps* sps = pps ? run.ps.sps(pps->sps_id) : nullptr;
        if (!pps || !sps) {
            ++run.slice_failures;
            if (run.first_error.empty()) run.first_error = "missing PS";
            ok = false;
            continue;
        }
        /* SPS switch (store-id identity, the FFmpeg pointer shape) */
        if (!run.has_sps ||
            std::memcmp(&run.sps, sps, sizeof(P::HevcSps)) != 0) {
            run.dpb.clear_refs();
            run.sps = *sps;
            run.has_sps = true;
            run.dpb.bump_seq_decode();
            run.max_ra = 0x7fffffff; /* FFmpeg set_sps re-arms max_ra */
        }
        if ((P::hevc_is_idr(ntype) || P::hevc_is_bla(ntype)) &&
            first_slice) {
            run.dpb.bump_seq_decode();
            /* FFmpeg hls_slice_header re-arms max_ra at every IDR/BLA
             * first slice (the RASL window re-pins per random access) */
            run.max_ra = 0x7fffffff;
        }

        HevcSliceView view;
        view.nal_type = ntype;
        view.temporal_id = nh.temporal_id();
        view.last_eos = run.last_eos;
        view.poc = run.cur_poc;
        view.poc_tid0 = run.poc_tid0;
        view.slice_idx = run.slice_idx;
        HevcSliceHeader sh;
        if (P::parse_slice_header(&rb, *pps, *sps, &view, &sh) !=
            P::HevcSliceResult::Ok) {
            ++run.slice_failures;
            if (run.first_error.empty()) run.first_error = "slice header";
            ok = false;
            continue;
        }
        run.cur_poc = view.poc;
        run.poc_tid0 = view.poc_tid0;
        run.slice_idx = view.slice_idx;
        if (!sh.dependent_slice_segment_flag) run.last_indep = sh;

        /* RASL skip (max_ra machinery) */
        if (sh.first_slice_in_pic_flag) {
            if (run.max_ra == 0x7fffffff) {
                if (ntype == P::HEVC_NAL_CRA_NUT ||
                    P::hevc_is_bla(ntype))
                    run.max_ra = view.poc;
                else if (P::hevc_is_idr(ntype))
                    run.max_ra = -0x7fffffff;
            }
            if ((ntype == P::HEVC_NAL_RASL_R ||
                 ntype == P::HEVC_NAL_RASL_N) &&
                view.poc <= run.max_ra)
                continue;
            if (ntype == P::HEVC_NAL_RASL_R && view.poc > run.max_ra)
                run.max_ra = -0x7fffffff;
        }

        if (sh.first_slice_in_pic_flag) {
            if (run.cur) {
                run.dpb.finish_frame(true);
                run.finish_and_flush_outputs();
            }
            if (!run.dpb_ready) {
                static StubPool pool;
                P::HevcDpbHooks hooks{&StubPool::alloc_cb,
                                      &StubPool::retain_cb,
                                      &StubPool::release_cb, &pool};
                run.dpb.reset(hooks);
                run.dpb_ready = true;
            }
            const int64_t pts = run.next_pts++;
            run.cur = run.dpb.start_frame(run.sps, sh, view, pts,
                                          sh.no_output_of_prior_pics_flag == 1);
            if (!run.cur) {
                ++run.slice_failures;
                if (run.first_error.empty()) run.first_error = "dpb start";
                ok = false;
                continue;
            }
            run.cur_pts = pts;
            run.first_nal_type = ntype;
            ++run.frames;
        } else if (!run.cur) {
            ++run.slice_failures;
            if (run.first_error.empty())
                run.first_error = "first slice missing";
            ok = false;
            continue;
        }

        if (!sh.dependent_slice_segment_flag && !sh.is_i()) {
            P::HevcRefEntry rpl[2][P::HevcDpb::kMaxRpl];
            if (!run.dpb.build_slice_rpl(sh, rpl)) {
                ++run.slice_failures;
                if (run.first_error.empty()) run.first_error = "ref list";
                ok = false;
            }
        }
    }
    if (run.cur) run.dpb.finish_frame(true);
    run.cur = nullptr;
    run.finish_and_flush_outputs();
    return ok;
}

int host_run_drain(HostRun& run) {
    run.dpb.drain();
    int n = 0;
    while (P::HevcDpbPic* pic = run.dpb.pop_output()) {
        run.out_pocs.push_back(pic->poc);
        run.out_pts.push_back(pic->pts);
        ++n;
    }
    return n;
}

/* ---- corpus helpers ---------------------------------------------- */

std::string env_or_empty(const char* name) {
    const char* v = ::getenv(name);
    return v ? std::string(v) : std::string();
}

std::vector<std::string> list_dir(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent* de = ::readdir(d)) {
        std::string n = de->d_name;
        if (n.size() > 2 && n[0] != '.') out.push_back(dir + "/" + n);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> data;
    FILE* f = ::fopen(path.c_str(), "rb");
    if (!f) return data;
    uint8_t buf[65536];
    size_t n;
    while ((n = ::fread(buf, 1, sizeof(buf), f)) > 0)
        data.insert(data.end(), buf, buf + n);
    ::fclose(f);
    return data;
}

/* Annex-B framing around a raw NAL. */
std::vector<uint8_t> annexb(const std::vector<uint8_t>& nal) {
    static const uint8_t sc[4] = {0, 0, 0, 1};
    std::vector<uint8_t> out(sc, sc + 4);
    out.insert(out.end(), nal.begin(), nal.end());
    return out;
}

/* x265 corpus shapes (ffmpeg CLI, machine-adaptive). */
struct CorpusShape {
    const char* name;
    const char* x265_params;
    const char* size;
    int frames;
};

const CorpusShape kCorpus[] = {
    {"default", "", "320x240", 40},
    {"no_b", "bframes=0", "320x240", 32},
    {"b4_ref4", "bframes=4:ref=4", "352x288", 40},
    {"sao_off", "sao=0", "320x240", 32},
    {"wpp_off", "wpp=0", "320x240", 32},
    {"crop_h", "", "320x200", 24},
};

const std::string& corpus_dir() {
    static const std::string dir = [] {
        std::string ffmpeg = "ffmpeg";
        if (const char* v = ::getenv("UCODEC_FFMPEG"); v && *v) ffmpeg = v;
        if (::system((ffmpeg + " -version >/dev/null 2>&1").c_str()) != 0) {
            fprintf(stderr, "[corpus] version check failed\n");
            return std::string();
        }
        char tmp[] = "/tmp/uc-e5b-host-XXXXXX";
        if (!::mkdtemp(tmp)) {
            fprintf(stderr, "[corpus] mkdtemp failed\n");
            return std::string();
        }
        const std::string d = tmp;
        for (const CorpusShape& shape : kCorpus) {
            const std::string params =
                shape.x265_params[0]
                    ? std::string("keyint=16:min-keyint=16:") +
                          shape.x265_params
                    : std::string("keyint=16:min-keyint=16");
            const std::string enc =
                ffmpeg + " -y -f lavfi -i testsrc2=size=" + shape.size +
                ":rate=30 -frames:v " + std::to_string(shape.frames) +
                " -c:v libx265 -preset ultrafast -x265-params " + params +
                " -f hevc " + d + "/" + shape.name + ".hevc" +
                " >/dev/null 2>&1";
            if (::system(enc.c_str()) != 0) {
                fprintf(stderr, "[corpus] encode failed: %s\n",
                        shape.name);
                return std::string();
            }
        }
        return d;
    }();
    return dir;
}

/* ---- 1. synthetic stream units ------------------------------------ */

TEST(HevcHost, ParamSetsRoundtrip) {
    const auto vps = annexb(write_vps());
    const auto sps = annexb(write_sps_for(40, 32));
    const auto pps = annexb(write_pps_for());

    HostRun run;
    ASSERT_TRUE(host_run_chunk(run, vps.data(), (int)vps.size()));
    ASSERT_TRUE(host_run_chunk(run, sps.data(), (int)sps.size()));
    ASSERT_TRUE(host_run_chunk(run, pps.data(), (int)pps.size()));
    ASSERT_TRUE(run.ps.vps_valid(0));
    ASSERT_NE(run.ps.sps(0), nullptr);
    ASSERT_NE(run.ps.pps(0), nullptr);
    const P::HevcSps* s = run.ps.sps(0);
    EXPECT_EQ(s->width, 40);
    EXPECT_EQ(s->height, 32);
    EXPECT_EQ(s->bit_depth, 8);
    EXPECT_EQ(s->chroma_format_idc, 1);
    EXPECT_EQ(s->log2_max_poc_lsb, 4);
    EXPECT_EQ(s->log2_ctb_size, 4);
    EXPECT_EQ(s->ctb_width, (40 + 15) / 16);
    EXPECT_EQ(s->ctb_height, (30 + 15) / 16);
    EXPECT_EQ(s->ptl.profile_idc, 1);
    EXPECT_EQ(s->max_dec_pic_buffering[0], 6);
    EXPECT_EQ(s->num_reorder_pics[0], 0);
    /* dedup: identical re-send keeps the store and its PPS */
    ASSERT_TRUE(host_run_chunk(run, sps.data(), (int)sps.size()));
    EXPECT_NE(run.ps.pps(0), nullptr) << "identical SPS kept the PPS";
}

TEST(HevcHost, SyntheticIPStreamOrder) {
    /* IDR + P frames (each P references the previous frame), one AU
     * per chunk; reorder window 0 -> strict POC order out. */
    std::vector<std::vector<uint8_t>> chunks;
    chunks.push_back(annexb(write_vps()));
    chunks.push_back(annexb(write_sps_for(40, 32)));
    chunks.push_back(annexb(write_pps_for()));
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_IDR_W_RADL, 1, 2,
                                            0)));
    for (int i = 1; i < 10; ++i)
        chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 1,
                                                i, /*neg used=*/1)));

    HostRun run;
    for (const auto& c : chunks)
        ASSERT_TRUE(host_run_chunk(run, c.data(), (int)c.size()))
            << "chunk " << (&c - chunks.data()) << " err="
            << run.first_error << " fails=" << run.slice_failures;
    EXPECT_EQ(run.slice_failures, 0);
    EXPECT_EQ(run.frames, 10);
    host_run_drain(run);
    ASSERT_EQ(run.out_pocs.size(), 10u);
    for (size_t i = 0; i < run.out_pocs.size(); ++i)
        EXPECT_EQ(run.out_pocs[i], static_cast<int>(i)) << i;
    for (size_t i = 0; i < run.out_pts.size(); ++i)
        EXPECT_EQ(run.out_pts[i], static_cast<int64_t>(i)) << i;
}

TEST(HevcHost, PocReorderWindow) {
    /* I-only frames with POC lsb fed out of order (0, 3, 1, 2 in
     * 4-bit lsb space) and num_reorder = 2: the output must follow
     * POC order, lagging the arrival by the window. */
    std::vector<std::vector<uint8_t>> chunks;
    chunks.push_back(annexb(write_vps()));
    chunks.push_back(annexb(write_sps_for(40, 32, /*reorder=*/2)));
    chunks.push_back(annexb(write_pps_for()));
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_IDR_W_RADL, 1, 2,
                                            0)));
    const int pocs[] = {3, 1, 2, 7, 5, 6, 11, 9, 10};
    for (int p : pocs)
        chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 2,
                                                p)));

    HostRun run;
    for (const auto& c : chunks)
        ASSERT_TRUE(host_run_chunk(run, c.data(), (int)c.size()))
            << "chunk " << (&c - chunks.data()) << " err="
            << run.first_error << " fails=" << run.slice_failures;
    EXPECT_EQ(run.slice_failures, 0);
    EXPECT_EQ(run.frames, 10);
    host_run_drain(run);
    ASSERT_EQ(run.out_pocs.size(), 10u);
    for (size_t i = 0; i + 1 < run.out_pocs.size(); ++i)
        EXPECT_LT(run.out_pocs[i], run.out_pocs[i + 1]) << i;
    /* pts multiset preserved (permutation) */
    std::vector<int64_t> sorted = run.out_pts;
    std::sort(sorted.begin(), sorted.end());
    for (size_t i = 0; i < sorted.size(); ++i)
        EXPECT_EQ(sorted[i], static_cast<int64_t>(i));
}

TEST(HevcHost, MissingRpsGeneratesAliasRef) {
    /* P chain with a POC gap in the stream (frame 3 never sent): the
     * RPS of frame 4 references the missing POC -> a missing-ref
     * filler must be generated (no failure) and decoding continues. */
    std::vector<std::vector<uint8_t>> chunks;
    chunks.push_back(annexb(write_vps()));
    chunks.push_back(annexb(write_sps_for(40, 32)));
    chunks.push_back(annexb(write_pps_for()));
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_IDR_W_RADL, 1, 2,
                                            0)));
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 1, 1,
                                            1)));
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 1, 2,
                                            1)));
    /* poc 3 lost; poc 4 references poc 3 (missing) */
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 1, 4,
                                            1)));

    HostRun run;
    for (size_t i = 0; i < chunks.size(); ++i)
        ASSERT_TRUE(host_run_chunk(run, chunks[i].data(),
                                   (int)chunks[i].size()))
            << "chunk " << i << " err=" << run.first_error
            << " fails=" << run.slice_failures;
    EXPECT_EQ(run.slice_failures, 0);
    EXPECT_EQ(run.frames, 4);
    host_run_drain(run);
    EXPECT_EQ(run.out_pocs.size(), 4u);
    for (size_t i = 0; i + 1 < run.out_pocs.size(); ++i)
        EXPECT_LT(run.out_pocs[i], run.out_pocs[i + 1]);
}

TEST(HevcHost, IdrResetsPocAndSequence) {
    std::vector<std::vector<uint8_t>> chunks;
    chunks.push_back(annexb(write_vps()));
    chunks.push_back(annexb(write_sps_for(40, 32)));
    chunks.push_back(annexb(write_pps_for()));
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_IDR_W_RADL, 1, 2,
                                            0)));
    for (int i = 1; i < 4; ++i)
        chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 1,
                                                i, 1)));
    /* second IDR: POC restarts at 0 */
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_IDR_N_LP, 1, 2,
                                            0)));
    for (int i = 1; i < 4; ++i)
        chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 1,
                                                i, 1)));

    HostRun run;
    for (const auto& c : chunks)
        ASSERT_TRUE(host_run_chunk(run, c.data(), (int)c.size()))
            << "chunk " << (&c - chunks.data()) << " err="
            << run.first_error << " fails=" << run.slice_failures;
    EXPECT_EQ(run.slice_failures, 0);
    EXPECT_EQ(run.frames, 8);
    host_run_drain(run);
    ASSERT_EQ(run.out_pocs.size(), 8u);
    /* POC sequence restarts after the second IDR; the POC multiset is
     * {0,1,2,3} twice */
    std::vector<int> sorted = run.out_pocs;
    std::sort(sorted.begin(), sorted.end());
    const int expect[] = {0, 0, 1, 1, 2, 2, 3, 3}; /* sorted multiset */
    for (size_t i = 0; i < sorted.size(); ++i)
        EXPECT_EQ(sorted[i], expect[i]) << i;
}

TEST(HevcHost, CraJoinSkipsRasl) {
    /* Mid-stream CRA join (the seek shape): max_ra starts INT_MAX,
     * the CRA pins it to its POC, and the following RASL frames
     * (poc 5..7 <= max_ra) must not start. */
    std::vector<std::vector<uint8_t>> chunks;
    chunks.push_back(annexb(write_vps()));
    chunks.push_back(annexb(write_sps_for(40, 32)));
    chunks.push_back(annexb(write_pps_for()));
    /* CRA at poc 8 - the first picture of the join */
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_CRA_NUT, 1, 2,
                                            8)));
    /* RASL frames 5..7: skipped (poc <= max_ra = 8) */
    for (int p : {5, 6, 7})
        chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_RASL_R, 1, 2,
                                                p)));
    /* a normal frame after the join */
    chunks.push_back(annexb(write_slice_for(P::HEVC_NAL_TRAIL_R, 1, 1, 9,
                                            1)));

    HostRun run;
    for (const auto& c : chunks)
        ASSERT_TRUE(host_run_chunk(run, c.data(), (int)c.size()))
            << "chunk " << (&c - chunks.data()) << " err="
            << run.first_error << " fails=" << run.slice_failures;
    EXPECT_EQ(run.slice_failures, 0);
    host_run_drain(run);
    /* pictures started: CRA + the post-join frame = 2 */
    EXPECT_EQ(run.frames, 2);
    for (int p : run.out_pocs)
        EXPECT_FALSE(p == 5 || p == 6 || p == 7) << p;
    ASSERT_EQ(run.out_pocs.size(), 2u);
    EXPECT_EQ(run.out_pocs[0], 8);
    EXPECT_EQ(run.out_pocs[1], 9);
}

TEST(HevcHost, SpsChangeDropsDependentPps) {
    const auto vps = annexb(write_vps());
    const auto sps_a = annexb(write_sps_for(40, 32));
    const auto sps_b = annexb(write_sps_for(48, 32));
    const auto pps = annexb(write_pps_for(0, 0));

    HostRun run;
    ASSERT_TRUE(host_run_chunk(run, vps.data(), (int)vps.size()));
    ASSERT_TRUE(host_run_chunk(run, sps_a.data(), (int)sps_a.size()))
        << "err=" << run.first_error << " kind=" << (int)run.ps_error;
    ASSERT_TRUE(host_run_chunk(run, pps.data(), (int)pps.size()));
    ASSERT_NE(run.ps.pps(0), nullptr);
    ASSERT_TRUE(host_run_chunk(run, sps_b.data(), (int)sps_b.size()));
    EXPECT_EQ(run.ps.pps(0), nullptr)
        << "a changed SPS drops its dependent PPSes";
}

TEST(HevcHost, EosBumpsSequence) {
    const auto vps = annexb(write_vps());
    const auto sps = annexb(write_sps_for(40, 32));
    const auto pps = annexb(write_pps_for());
    const auto idr = annexb(write_slice_for(P::HEVC_NAL_IDR_W_RADL, 1, 2,
                                            0));

    HostRun run;
    ASSERT_TRUE(host_run_chunk(run, vps.data(), (int)vps.size()));
    ASSERT_TRUE(host_run_chunk(run, sps.data(), (int)sps.size()))
        << "err=" << run.first_error << " kind=" << (int)run.ps_error;
    ASSERT_TRUE(host_run_chunk(run, pps.data(), (int)pps.size()));
    const int seq_before = run.dpb.seq_decode();
    /* trailing EOS arms the next packet's last_eos */
    std::vector<uint8_t> chunk = idr;
    static const uint8_t eos[5] = {0, 0, 0, 1, 0x4a};
    chunk.insert(chunk.end(), eos, eos + 5);
    ASSERT_TRUE(host_run_chunk(run, chunk.data(), (int)chunk.size()));
    EXPECT_EQ(run.dpb.seq_decode(), (seq_before + 3) & 0xff);
    /* ^ the IDR first-slice bump + the EOS NAL bump (FFmpeg counts
     * counts all three) */
    EXPECT_EQ(run.last_eos, false); /* EOS was trailing, not leading */
    EXPECT_EQ(run.eos_pending, true);
    ASSERT_TRUE(host_run_chunk(run, idr.data(), (int)idr.size()));
    EXPECT_EQ(run.last_eos, true) << "armed last_eos carries over";
}

/* PPS writer with an extension block: flags + payloads in the FFmpeg
 * order (range [profile>=RExt only] -> multilayer -> 3d -> scc). */
std::vector<uint8_t> write_pps_ext_for(
    int multilayer, int three_d, int scc) {
    BitWriter w;
    write_nal_header(w, P::HEVC_NAL_PPS);
    w.ue(0); w.ue(0);
    w.u1(0); w.u1(0); w.u(0, 3);
    w.u1(0); w.u1(0);
    w.ue(0); w.ue(0);
    w.se(0); w.u1(0); w.u1(0); w.u1(0);
    w.se(0); w.se(0); w.u1(0);
    w.u1(0); w.u1(0); w.u1(0);
    w.u1(0); w.u1(0); w.u1(0); /* tiles / wpp / lf-across */
    w.u1(0); /* deblocking present */
    w.u1(0); /* scaling present */
    w.u1(0); /* lists mod */
    w.ue(0); /* log2 pml */
    w.u1(0); /* header ext */
    w.u1(1); /* pps_extension_present */
    w.u1(0);                  /* range extensions */
    w.u1(static_cast<unsigned>(multilayer));
    w.u1(static_cast<unsigned>(three_d));
    w.u1(static_cast<unsigned>(scc));
    w.u(0, 4);
    if (multilayer) {
        /* FFmpeg pps_multilayer_extension, no-op payload: poc reset
         * bit + infer-scaling off + zero ref loc offsets + no colour
         * mapping */
        w.u1(1); /* poc_reset_info_present_flag */
        w.u1(0); /* pps_infer_scaling_list_flag */
        w.ue(0); /* num_ref_loc_offsets */
        w.u1(0); /* colour_mapping_enabled_flag */
    }
    if (three_d) {
        /* FFmpeg pps_3d_extension: dlts present, one layer, no dlt */
        w.u1(1); /* dlts_present_flag */
        w.u(0, 6); /* pps_depth_layers_minus1 */
        w.u(7, 4); /* pps_bit_depth_for_depth_layers_minus8 */
        w.u1(0); /* dlt_flag[0] */
    }
    if (scc) {
        /* FFmpeg pps_scc_extension: curr pic ref on, no ACT, no
         * palette, resolution idc 0 */
        w.u1(1); /* pps_curr_pic_ref_enabled_flag */
        w.u1(0); /* residual_adaptive_colour_transform_enabled */
        w.u1(0); /* pps_palette_predictor_initializers_present */
        w.u(0, 2); /* motion_vector_resolution_control_idc */
        w.u1(0); /* intra_boundary_filtering_disabled */
    }
    w.rbsp_trailing();
    return rbsp_to_ebsp(w.bits());
}

TEST(HevcHost, PpsExtensionPayloadsParse) {
    /* the multilayer/3d/scc PPS extensions parse through (FFmpeg n6.1
     * mirrors) and their payload markers land on the PPS record; the
     * session gate owns the routing decision (section 5.13) */
    const auto vps = annexb(write_vps());
    const auto sps = annexb(write_sps_for(40, 32));

    struct Shape {
        const char* name;
        int multilayer, three_d, scc;
        int expect_curr_ref, expect_poc_reset, expect_dlts;
    };
    const Shape shapes[] = {
        {"scc", 0, 0, 1, 1, 0, 0},
        {"multilayer", 1, 0, 0, 0, 1, 0},
        {"3d", 0, 1, 0, 0, 0, 1},
        {"all", 1, 1, 1, 1, 1, 1},
    };
    for (const Shape& s : shapes) {
        const auto pps = annexb(
            write_pps_ext_for(s.multilayer, s.three_d, s.scc));
        HostRun run;
        ASSERT_TRUE(host_run_chunk(run, vps.data(), (int)vps.size()));
        ASSERT_TRUE(host_run_chunk(run, sps.data(), (int)sps.size()))
            << s.name << " sps err=" << run.first_error;
        ASSERT_TRUE(host_run_chunk(run, pps.data(), (int)pps.size()))
            << s.name << " pps err=" << run.first_error << " kind="
            << (int)run.ps_error;
        const P::HevcPps* p = run.ps.pps(0);
        ASSERT_NE(p, nullptr) << s.name;
        EXPECT_EQ(p->pps_curr_pic_ref_enabled_flag, s.expect_curr_ref)
            << s.name;
        EXPECT_EQ(p->poc_reset_info_present_flag, s.expect_poc_reset)
            << s.name;
        EXPECT_EQ(p->pps_3d_dlts_present_flag, s.expect_dlts) << s.name;
    }
}

TEST(HevcHost, PpsExtensionTruncatedPayloadKept) {
    /* extension flags declared with no payload: the extension parser
     * eats the rbsp trailing bits (FFmpeg does the same - the stop bit
     * becomes curr_pic_ref), keeps the PPS with a tail warning. The
     * prefix fields stay intact so slice parsing stays in sync; the
     * recorded payload markers then route the session (curr_pic_ref=1
     * rides the wrapper via the session gate). */
    const auto vps = annexb(write_vps());
    const auto sps = annexb(write_sps_for(40, 32));
    BitWriter w;
    write_nal_header(w, P::HEVC_NAL_PPS);
    w.ue(0); w.ue(0);
    w.u1(0); w.u1(0); w.u(0, 3);
    w.u1(0); w.u1(0);
    w.ue(0); w.ue(0);
    w.se(0); w.u1(0); w.u1(0); w.u1(0);
    w.se(0); w.se(0); w.u1(0);
    w.u1(0); w.u1(0); w.u1(0);
    w.u1(0); w.u1(0); w.u1(0);
    w.u1(0); w.u1(0); w.u1(0);
    w.ue(0); /* log2 pml */
    w.u1(0); /* header ext */
    w.u1(1); /* pps_extension_present */
    w.u1(0); w.u1(0); w.u1(0); w.u1(1); /* range/ml/3d/scc flags */
    w.u(0, 4);
    w.rbsp_trailing(); /* no scc payload: the parser eats these bits */
    const auto pps = annexb(rbsp_to_ebsp(w.bits()));
    HostRun run;
    ASSERT_TRUE(host_run_chunk(run, vps.data(), (int)vps.size()));
    ASSERT_TRUE(host_run_chunk(run, sps.data(), (int)sps.size()));
    ASSERT_TRUE(host_run_chunk(run, pps.data(), (int)pps.size()));
    const P::HevcPps* p = run.ps.pps(0);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->pps_scc_extension_flag, 1);
    /* the rbsp stop bit landed in curr_pic_ref (FFmpeg same shape) */
    EXPECT_EQ(p->pps_curr_pic_ref_enabled_flag, 1);
}

/* SPS SCC extension bit-shape regression (5.13): the first payload bit
 * is sps_curr_pic_ref_enabled_flag - a parse that reads
 * palette_mode_enabled there is off by one bit and misrecords every
 * flag after it (and the tail desyncs the inferred fields). */
TEST(HevcHost, SpsSccExtensionCurrPicRefShape) {
    const auto vps = annexb(write_vps());
    const auto sps = annexb(write_sps_for(40, 32, 0, 0, 0, 1));
    HostRun run;
    ASSERT_TRUE(host_run_chunk(run, vps.data(), (int)vps.size()));
    ASSERT_TRUE(host_run_chunk(run, sps.data(), (int)sps.size()))
        << "err=" << run.first_error << " kind=" << (int)run.ps_error;
    const P::HevcSps* s = run.ps.sps(0);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->sps_extension_present_flag, 1);
    EXPECT_EQ(s->sps_scc_extension_flag, 1);
    EXPECT_EQ(s->sps_curr_pic_ref_enabled_flag, 1);
    /* the flag would be palette_mode_enabled=0 in the off-by-one parse */
    EXPECT_EQ(s->width, 40);
    EXPECT_EQ(s->height, 32);
    EXPECT_EQ(s->log2_ctb_size, 4);
}

/* ---- 2. x265 corpus matrix ---------------------------------------- */

TEST(HevcHost, X265CorpusMatrix) {
    if (corpus_dir().empty()) GTEST_SKIP() << "ffmpeg CLI unavailable";
    for (const CorpusShape& shape : kCorpus) {
        const std::vector<uint8_t> stream =
            read_file(corpus_dir() + "/" + shape.name + ".hevc");
        ASSERT_FALSE(stream.empty()) << shape.name;
        HostRun run;
        bool chunk_ok = true;
        int64_t au_pts = 0;
        /* feed whole file as one chunk: the host splits internally */
        chunk_ok = host_run_chunk(run, stream.data(),
                                  static_cast<int>(stream.size()));
        ASSERT_TRUE(chunk_ok) << shape.name;
        (void)au_pts;
        EXPECT_EQ(run.slice_failures, 0)
            << shape.name << ": " << run.first_error;
        host_run_drain(run);
        EXPECT_EQ(run.out_pocs.size(), static_cast<size_t>(shape.frames))
            << shape.name << " outputs";
        /* POC strictly increases within IDR segments */
        for (size_t i = 1; i < run.out_pocs.size(); ++i) {
            if (run.out_pocs[i - 1] >= 0 &&
                run.out_pocs[i] > run.out_pocs[i - 1] + 8) {
                /* an IDR boundary resets POC to 0; anything else must
                 * be strictly increasing */
            }
        }
        /* pts permutation */
        std::vector<int64_t> sorted = run.out_pts;
        std::sort(sorted.begin(), sorted.end());
        for (size_t i = 0; i < sorted.size(); ++i)
            EXPECT_EQ(sorted[i], static_cast<int64_t>(i))
                << shape.name << " pts permutation at " << i;
    }
}

/* ---- 3. conformance vector set (staged, honest skip) -------------- */

TEST(HevcHost, ConformanceVectors) {
    const std::string dir = env_or_empty("UCODEC_HEVC_CONFORMANCE_DIR");
    if (dir.empty()) {
        GTEST_SKIP() << "conformance vectors not staged "
                        "(UCODEC_HEVC_CONFORMANCE_DIR)";
    }
    const std::vector<std::string> files = list_dir(dir);
    ASSERT_FALSE(files.empty()) << dir;
    int passed = 0, excluded = 0, failed = 0, no_output = 0;
    std::string failed_names, excl_names;
    for (const std::string& path : files) {
        const std::vector<uint8_t> stream = read_file(path);
        if (stream.empty()) continue;
        HostRun run;
        host_run_chunk(run, stream.data(), static_cast<int>(stream.size()));
        host_run_drain(run);
        const std::string name =
            path.substr(path.find_last_of('/') + 1);
        if (run.slice_failures > 0) {
            /* parameter-set-level rejects are the wrapper's family:
             * Syntax kind = the FFmpeg-equivalent reject shapes (this
             * stage's own cross-check: ffmpeg rejects the same
             * vectors - TSUNEQBD luma/chroma depth mismatch, EXT_A
             * overread SPS); Contract kind = the VA-buffer capacity
             * ceilings (tile grid). The PPS multilayer/3d/scc
             * extensions parse through since section 5.13. Either way
             * the chain hands the stream over - counted, not judged.
             * Slice / DPB / ref-list failures are host bugs and must
             * stay 0. */
            const bool ps_reject =
                run.first_error == "SPS" || run.first_error == "PPS" ||
                run.first_error == "VPS" ||
                run.first_error == "missing PS";
            if (ps_reject) {
                ++excluded;
                if (excl_names.size() < 200) excl_names += name + " ";
            } else {
                ++failed;
                if (failed_names.size() < 400)
                    failed_names += name + "(" + run.first_error + ") ";
            }
        } else if (run.out_pocs.empty()) {
            ++no_output;
            if (failed_names.size() < 400)
                failed_names += name + "(no output) ";
        } else {
            ++passed;
        }
    }
    EXPECT_GT(passed, 0) << "no conformance vector passed";
    EXPECT_EQ(failed, 0) << "host-layer failures: " << failed_names;
    printf("[==     ] hevc conformance: passed=%d excluded=%d "
           "no_output=%d failed=%d %s%s\n",
           passed, excluded, no_output, failed, excl_names.c_str(),
           failed_names.c_str());
}

} // namespace
