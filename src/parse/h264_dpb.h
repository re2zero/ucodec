// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2003 Michael Niedermayer
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 decoded picture buffer + POC engine + reference list
 * construction (E5 host layer). A faithful port of the FFmpeg n6.1
 * semantics (h264_refs.c, ff_h264_init_poc, h264_field_start gap
 * handling, h264_select_output_frame) for frame-based progressive
 * streams. Engine-neutral: surfaces are opaque "slots" allocated
 * through hooks, so unit tests run without a GPU and the VA adapter
 * maps slots to VASurfaceIDs.
 *
 * Missing-frame policy (frame_num gaps, RA packet loss): FFmpeg
 * allocates a picture per missing frame and - under hwaccel - leaves
 * its content undefined. We alias the missing picture's surface to the
 * previous reference instead: visually a repeat of the last decoded
 * frame, zero GPU work, and the lossy-link frame counts stay aligned.
 * Deviation from the historical wrapper documented in DESIGN-ENGINES
 * section 5.10. */
#ifndef UCODEC_SRC_PARSE_H264_DPB_H
#define UCODEC_SRC_PARSE_H264_DPB_H

#include <cstdint>
#include <cstring>
#include <vector>

#include "h264_ps.h"
#include "h264_slice.h"

namespace ucodec {
namespace parse {

/* Flag values match VA_PICTURE_H264_* (both derive from the same spec
 * marking table); the VA adapter maps them directly. */
enum : uint32_t {
    H264_PIC_INVALID = 0x1,
    H264_PIC_TOP_FIELD = 0x2,
    H264_PIC_BOTTOM_FIELD = 0x4,
    H264_PIC_SHORT_REF = 0x8,
    H264_PIC_LONG_REF = 0x10,
};

/* One DPB entry. Lives in the DPB array until emitted and
 * unreferenced; slots are hook-owned surfaces. */
struct H264DpbPic {
    int slot = -1; /* surface slot; -1 = none */
    int frame_num = 0;
    int poc = 0; /* display POC (frames: = field_poc[0]) */
    int64_t pts = 0; /* engine-side pts (set by the adapter at start) */
    int field_poc[2] = {0x7fffffff, 0x7fffffff};
    bool is_ref = false;
    bool long_ref = false;
    int pic_id = 0; /* long-term pic num (frame_idx when long) */
    bool key = false;
    bool is_b_type = false; /* picture is a B frame (output heuristic) */
    bool mmco_reset_flag = false;
    bool nonexisting = false; /* frame_num-gap filler */
    bool invalid_gap = false;
    bool recovered = false;
    bool emitted = false;   /* left the output queue */
    bool in_queue = false;  /* still in delayed_pic */
    bool held = false;      /* sitting in the ready queue (the caller's
                               output ref - the entry must not recycle
                               until popped and delivered) */
    /* missing-frame surface alias: this entry borrowed another slot's
     * content (repeat-previous concealment); the slot is retained. */
    bool alias = false;
    int alias_slot = -1;

    /* VA form: frame_idx = long_ref ? pic_id : frame_num (FFmpeg
     * fill_vaapi_pic); field POCs clamp INT_MAX to 0. */
    uint32_t va_flags() const {
        uint32_t f = 0;
        if (is_ref) f |= long_ref ? H264_PIC_LONG_REF : H264_PIC_SHORT_REF;
        return f;
    }
    uint32_t va_frame_idx() const {
        return static_cast<uint32_t>(long_ref ? pic_id : frame_num);
    }
};

struct H264DpbHooks {
    /* Allocate a fresh surface slot; returns -1 when exhausted. The
     * slot starts with one reference (the DPB's). */
    int (*alloc)(void* user) = nullptr;
    /* Add/remove a reference (missing-frame aliasing). */
    void (*retain)(void* user, int slot) = nullptr;
    void (*release)(void* user, int slot) = nullptr;
    void* user = nullptr;
};

/* Reference list entry (per slice, VA RefPicList form). */
struct H264RefEntry {
    int slot = -1;
    uint32_t flags = H264_PIC_INVALID;
    uint32_t frame_idx = 0;
    int top_poc = 0;
    int bottom_poc = 0;
};

class H264Dpb {
public:
    static constexpr int kMaxShort = 32;
    static constexpr int kMaxDpb = 32; /* FFmpeg DPB[2*16] */
    static constexpr int kMaxDelayed = 32;
    static constexpr int kMaxList = 32;

    /* Full session reset (new SPS or seek). */
    void reset(const H264Sps& sps, const H264DpbHooks& hooks);

    /* Start a picture from its first parsed slice: frame_num gap
     * fillers, surface allocation, POC derivation, output decision for
     * the queue (FFmpeg h264_field_start + h264_select_output_frame).
     * Returns the current picture or nullptr on failure. */
    H264DpbPic* start_frame(const H264Sps& sps,
                            const H264SliceHeader& first);

    /* Finish the current picture: ref marking (MMCO or sliding
     * window), POC state commit, recovery marking (FFmpeg
     * ff_h264_field_end). `decode_ok=false` keeps the picture out of
     * references (decode pipeline failed for it). */
    bool finish_frame(const H264Sps& sps, const H264SliceHeader& first,
                      bool decode_ok);

    /* Build this slice's reference lists (initial + modification +
     * default fill). out[list][i], i < 32 (rest stays invalid). */
    bool build_ref_lists(const H264Sps& sps, const H264SliceHeader& sl,
                         H264RefEntry out[2][kMaxList]);

    /* Pop the next output frame (in POC order per the delayed_pic
     * rules); nullptr when nothing is due. The caller must deliver
     * (download/export) it before the surface is released - delivery
     * happens synchronously inside the decode call. */
    H264DpbPic* pop_output();

    /* Flush: everything still queued becomes output (POC order). */
    void drain();
    void destroy(); /* release all slots (session teardown) */

    /* Reference views for the picture-params fill (short refs in
     * DPB order, long refs by index; nullptr past the end). */
    int short_count() const { return short_ref_count_; }
    const H264DpbPic* short_at(int i) const {
        return i >= 0 && i < short_ref_count_ ? short_ref_[i] : nullptr;
    }
    const H264DpbPic* long_at(int i) const {
        return i >= 0 && i < 16 ? long_ref_[i] : nullptr;
    }

    /* IDR (or post-recovery) state - probes and tests use it. */
    bool recovered() const { return frame_recovered_idr_; }

private:
    struct RefPtr {
        H264DpbPic* pic = nullptr;
        int structure = 3; /* 3 = frame */
        int poc = 0;
        int pic_id = 0;
        bool is_ref = false;
    };

    /* DPB bookkeeping (FFmpeg array shapes). */
    H264DpbPic dpb_[kMaxDpb];
    /* pointer arrays zero-init: entries beyond the counts are read by
     * full-array sweeps (ReferenceFrames fill, long-ref list build) */
    H264DpbPic* short_ref_[kMaxShort] = {};
    int short_ref_count_ = 0;
    H264DpbPic* long_ref_[16] = {};
    int long_ref_count_ = 0;
    H264DpbPic* delayed_[kMaxDelayed] = {};
    int delayed_count_ = 0;
    std::vector<H264DpbPic*> ready_; /* emitted, awaiting delivery */

    /* POC engine state (FFmpeg H264POCContext). */
    struct PocState {
        int frame_num = 0;
        int prev_frame_num = 0;
        int frame_num_offset = 0;
        int prev_frame_num_offset = 0;
        int poc_msb = 0;
        int prev_poc_msb = 0;
        int poc_lsb = 0;
        int prev_poc_lsb = 0;
        int delta_poc_bottom = 0;
        int delta_poc[2] = {0, 0};
    } poc_;

    /* Output policy state (FFmpeg select_output_frame). */
    int last_pocs_[16];
    int next_outputed_poc_ = -0x7fffffff;
    int has_b_frames_ = 0;
    bool bitstream_restriction_ = false;
    bool frame_recovered_idr_ = false;
    bool mmco_reset_seen_ = false;

    H264DpbPic* cur_ = nullptr;
    H264DpbHooks hooks_;

    /* helpers (FFmpeg names kept for review) */
    H264DpbPic* alloc_pic(const H264Sps& sps, int frame_num);
    void free_pic(H264DpbPic* pic);
    void unreference_pic(H264DpbPic* pic, uint32_t refmask);
    H264DpbPic* find_short(int frame_num, int* idx);
    void remove_short_at_index(int i);
    H264DpbPic* remove_short(int frame_num, uint32_t refmask);
    H264DpbPic* remove_long(int i, uint32_t refmask);
    void remove_all_refs();
    bool execute_ref_marking(const H264Sps& sps,
                             const H264SliceHeader& first,
                             bool force_sliding = false);
    void generate_sliding_window_mmcos(const H264Sps& sps);
    bool init_poc(const H264Sps& sps, const H264SliceHeader& first,
                  int* field_poc);
    void select_output_frame(const H264Sps& sps);
    int build_def_list(RefPtr* def, int def_len, H264DpbPic** in, int len,
                       bool is_long);
    int add_sorted(H264DpbPic** sorted, H264DpbPic** src, int len,
                   int limit, bool dir);
    bool apply_rplm(const H264Sps& sps, const H264SliceHeader& sl,
                    RefPtr (*lists)[kMaxList], int list);
    void fill_va_pic(H264RefEntry* dst, const H264DpbPic* pic);
    void release_unused(H264DpbPic* keep);
};

} // namespace parse
} // namespace ucodec

#endif
