// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2012-2013 Guillaume Martres
// SPDX-FileCopyrightText: 2012-2013 Gildas Cocherel
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC decoded picture buffer + RPS engine + reference list
 * construction + output policy (E5b host layer). A faithful port of
 * the FFmpeg n6.1 semantics (hevc_refs.c: ff_hevc_set_new_ref,
 * ff_hevc_frame_rps, ff_hevc_bump_frame, ff_hevc_output_frame,
 * ff_hevc_slice_rpl) for progressive single-layer streams.
 * Engine-neutral: surfaces are opaque "slots" allocated through
 * hooks, so unit tests run without a GPU and the VA adapter maps
 * slots to VASurfaceIDs.
 *
 * Missing-RPS-reference policy (lost packets, dirty joins): FFmpeg
 * allocates a fresh surface with undefined content under hwaccel; we
 * alias the missing entry to the previous reference's surface instead
 * (repeat-previous concealment, zero GPU work) - the same deviation
 * the h264 host records (DESIGN-ENGINES section 5.10). Missing
 * entries carry the invalid sequence tag and live exactly one frame
 * cycle, like FFmpeg's unref_missing_refs. */
#ifndef UCODEC_SRC_PARSE_HEVC_DPB_H
#define UCODEC_SRC_PARSE_HEVC_DPB_H

#include <cstdint>
#include <vector>

#include "hevc_ps.h"
#include "hevc_slice.h"

namespace ucodec {
namespace parse {

/* DPB frame flags (FFmpeg HEVC_FRAME_FLAG_* values). */
enum : uint32_t {
    HEVC_FRAME_FLAG_OUTPUT = 1u << 0,
    HEVC_FRAME_FLAG_SHORT_REF = 1u << 1,
    HEVC_FRAME_FLAG_LONG_REF = 1u << 2,
    HEVC_FRAME_FLAG_BUMPING = 1u << 3,
};

/* FFmpeg sequence-counter shapes. */
constexpr int kHevcSeqMask = 0xff;
constexpr int kHevcSeqInvalid = kHevcSeqMask + 1;

/* RPS candidate list kinds (FFmpeg RPSType order). */
enum HevcRpsType {
    ST_CURR_BEF = 0,
    ST_CURR_AFT,
    ST_FOLL,
    LT_CURR,
    LT_FOLL,
    NB_RPS_TYPE,
};

/* One DPB entry. Lives in the DPB array until emitted and
 * unreferenced; slots are hook-owned surfaces. */
struct HevcDpbPic {
    int slot = -1; /* surface slot; -1 = none */
    int poc = 0;
    int64_t pts = 0; /* engine-side pts (set by the adapter) */
    uint32_t flags = 0; /* HEVC_FRAME_FLAG_* combination */
    int sequence = 0;   /* seq_decode at creation; kHevcSeqInvalid =
                           missing-RPS filler */
    bool key = false;   /* IRAP */
    bool alive = false; /* slot owned */
    bool held = false;  /* sitting in the ready queue (the caller's
                           output ref - the entry must not recycle
                           until popped and delivered) */
    bool alias = false; /* missing-ref surface alias */
    int alias_slot = -1;
};

struct HevcDpbHooks {
    int (*alloc)(void* user) = nullptr;
    void (*retain)(void* user, int slot) = nullptr;
    void (*release)(void* user, int slot) = nullptr;
    void* user = nullptr;
};

/* Reference list entry (per slice): a DPB pointer + long-term mark;
 * the VA adapter maps the picture to its ReferenceFrames index. */
struct HevcRefEntry {
    HevcDpbPic* pic = nullptr;
    bool is_long_term = false;
};

class HevcDpb {
public:
    static constexpr int kMaxDpb = 32; /* FFmpeg DPB[32] */
    static constexpr int kMaxRpl = kHevcMaxRefs;

    void reset(const HevcDpbHooks& hooks);

    /* ---- session counters (adapter mirrors HEVCContext) ---- */
    int seq_decode() const { return seq_decode_; }
    int seq_output() const { return seq_output_; }
    void bump_seq_decode() {
        seq_decode_ = (seq_decode_ + 1) & kHevcSeqMask;
    }
    void clear_refs(); /* ff_hevc_clear_refs: drop ref marks, keep
                          output-pending frames */
    void flush_dpb();  /* ff_hevc_flush_dpb: drop everything (seek) */

    /* ff_hevc_set_new_ref + ff_hevc_frame_rps + bump + output
     * decision (hevc_frame_start). The slice view supplies the
     * session state (POC, NAL type); `pts` seeds the engine-side
     * pts. Returns the current picture or nullptr on failure
     * (duplicate POC, allocation/RPS failure). */
    HevcDpbPic* start_frame(const HevcSps& sps, const HevcSliceHeader& sh,
                            const HevcSliceView& view, int64_t pts,
                            bool no_rasl_output_flag);

    /* decode_ok=false fully unrefs the current picture (broken
     * pipeline); otherwise the picture stays as the RPS marked it -
     * HEVC marking is entirely RPS-driven (nothing to do at finish). */
    void finish_frame(bool decode_ok);

    /* ff_hevc_slice_rpl for one independent inter slice:
     * out[list][i], i < 16. */
    bool build_slice_rpl(const HevcSliceHeader& sh,
                         HevcRefEntry out[2][kMaxRpl]);

    /* Pop the next output frame (min POC per ff_hevc_output_frame);
     * nullptr when nothing is due. The caller delivers synchronously
     * inside the decode call. */
    HevcDpbPic* pop_output();

    /* Flush: everything queued becomes output in POC order (the
     * flush=1 shape FFmpeg's EOF drain produces). */
    void drain();
    void destroy(); /* release all slots (session teardown) */

    /* ---- views for the VA picture-params fill ---- */
    /* rps_type bits for a DPB picture relative to the current
     * picture's RPS (VA_PICTURE_HEVC_RPS_* shape; 0 = not listed). */
    int rps_type_of(const HevcDpbPic* pic) const;
    /* DPB iteration for the ReferenceFrames fill (short/long refs,
     * current excluded - SCC is out of contract). */
    const HevcDpbPic* dpb_at(int i) const { return &dpb_[i]; }

    /* Bookkeeping for the missing-ref alias source (the previous
     * decoded reference). */
    int prev_ref_slot() const { return prev_ref_slot_; }

private:
    HevcDpbPic* alloc_pic(int poc, int sequence);
    void unref_pic(HevcDpbPic* pic, uint32_t flags);
    void mark_ref(HevcDpbPic* pic, uint32_t flag);
    HevcDpbPic* find_ref_idx(int poc, bool use_msb, const HevcSps& sps);
    HevcDpbPic* generate_missing_ref(int poc);
    bool add_candidate_ref(HevcRpsType list, int poc, uint32_t flag,
                           bool use_msb, const HevcSps& sps);
    bool frame_rps(const HevcSps& sps, const HevcSliceHeader& sh,
                   bool is_idr);
    void bump_frame(const HevcSps& sps);
    /* irap_bump_pending = the current picture is IRAP with
     * no_rasl_output (the FFmpeg head branch of output_frame; runs on
     * this picture's first output call); no_output_prior selects the
     * drop-vs-bump shape inside the branch */
    int output_frame(const HevcSps& sps, int flush, bool irap_bump_pending,
                     bool no_output_prior);
    void emit(HevcDpbPic* pic);

    HevcDpbPic dpb_[kMaxDpb];
    /* the five RPS candidate lists of the current picture (FFmpeg
     * s->rps[]) */
    struct RpsList {
        HevcDpbPic* ref[kHevcMaxRefs] = {};
        int nb_refs = 0;
    };
    RpsList rps_[NB_RPS_TYPE];

    std::vector<HevcDpbPic*> ready_; /* emitted, awaiting delivery */
    int seq_decode_ = 0;
    int seq_output_ = 0;
    int prev_ref_slot_ = -1;
    HevcDpbPic* cur_ = nullptr;
    HevcDpbHooks hooks_;
};

} // namespace parse
} // namespace ucodec

#endif
