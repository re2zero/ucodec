// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 decoded picture buffer, POC engine and reference list
 * construction (E5 host layer), from ITU-T Rec. H.264:
 *   8.2.1    picture order count derivation
 *   8.2.4    reference picture list initialization and modification
 *   8.2.5    reference picture marking (sliding window and MMCO)
 *   C.4.4    picture output order
 *   C.4.5.3  bumping process
 *
 * Engine-neutral: surfaces are opaque "slots" allocated through hooks,
 * so unit tests run without a GPU and the VA adapter maps slots to
 * VASurfaceIDs.
 *
 * Missing-frame policy (frame_num gaps, RA packet loss): the
 * specification creates a non-existing picture per gap. Under a
 * hardware session its content would be undefined; we alias the
 * missing picture's surface to the previous reference instead - the
 * viewer sees a repeat of the last decoded frame, no GPU work is
 * spent, and the lossy-link picture counts stay aligned. Documented
 * in DESIGN-ENGINES section 5.10. */
#ifndef UCODEC_SRC_PARSE_H264_DPB_H
#define UCODEC_SRC_PARSE_H264_DPB_H

#include <cstdint>
#include <cstring>
#include <vector>

#include "h264_ps.h"
#include "h264_slice.h"

namespace ucodec {
namespace parse {

/* Flag values match VA_PICTURE_H264_* (both derive from the marking
 * states of 8.2.5); the VA adapter maps them directly. */
enum : uint32_t {
    H264_PIC_INVALID = 0x1,
    H264_PIC_TOP_FIELD = 0x2,
    H264_PIC_BOTTOM_FIELD = 0x4,
    H264_PIC_SHORT_REF = 0x8,
    H264_PIC_LONG_REF = 0x10,
};

/* One DPB entry. Lives in the array until emitted and unreferenced;
 * slots are hook-owned surfaces. */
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

    /* VA form: frame_idx = long_ref ? pic_id : frame_num (the picture
     * parameter buffer form); field POCs clamp INT_MAX to 0. */
    uint32_t va_flags() const {
        uint32_t flags = 0;
        if (is_ref)
            flags |= long_ref ? H264_PIC_LONG_REF : H264_PIC_SHORT_REF;
        return flags;
    }
    uint32_t va_frame_idx() const {
        return static_cast<uint32_t>(long_ref ? pic_id : frame_num);
    }
};

struct H264DpbHooks {
    /* Allocate a fresh surface slot; -1 when exhausted. The slot
     * starts with one reference (the DPB's). */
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
    static constexpr int kMaxDpb = 32; /* 16 frame refs + reorder */
    static constexpr int kMaxDelayed = 32;
    static constexpr int kMaxList = 32;

    /* Full session reset (new SPS or seek). */
    void reset(const H264Sps& sps, const H264DpbHooks& hooks);

    /* Start a picture from its first parsed slice: frame_num gap
     * fillers, surface allocation, POC derivation and the output
     * decision. Returns the current picture or nullptr on failure. */
    H264DpbPic* start_frame(const H264Sps& sps,
                            const H264SliceHeader& first);

    /* Finish the current picture: reference marking (MMCO or sliding
     * window), POC state commit. decode_ok=false keeps the picture out
     * of the reference lists (the decode pipeline failed for it). */
    bool finish_frame(const H264Sps& sps, const H264SliceHeader& first,
                      bool decode_ok);

    /* Build this slice's reference lists (initial + modification +
     * default fill). out[list][i], i < 32 (the rest stays invalid). */
    bool build_ref_lists(const H264Sps& sps, const H264SliceHeader& sl,
                         H264RefEntry out[2][kMaxList]);

    /* Pop the next output frame (in POC order per the bumping process);
     * nullptr when nothing is due. The caller must deliver (download/
     * export) it before the surface is released - delivery happens
     * synchronously inside the decode call. */
    H264DpbPic* pop_output();

    /* Flush: everything still queued becomes output (POC order). */
    void drain();
    void destroy(); /* release all slots (session teardown) */

    /* Reference views for the picture-params fill (short refs in DPB
     * order, long refs by index; nullptr past the end). */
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

    H264DpbPic dpb_[kMaxDpb];
    /* Pointer arrays zero-initialized: full-array sweeps read entries
     * beyond the counts (reference fill, long-term list build). */
    H264DpbPic* short_ref_[kMaxShort] = {};
    int short_ref_count_ = 0;
    H264DpbPic* long_ref_[16] = {};
    int long_ref_count_ = 0;
    H264DpbPic* delayed_[kMaxDelayed] = {};
    int delayed_count_ = 0;
    std::vector<H264DpbPic*> ready_; /* emitted, awaiting delivery */

    /* POC state (8.2.1). */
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

    /* Output policy state (C.4.4/C.4.5). */
    int last_pocs_[16];
    int next_outputed_poc_ = -0x7fffffff;
    int has_b_frames_ = 0;
    bool bitstream_restriction_ = false;
    bool frame_recovered_idr_ = false;
    bool mmco_reset_seen_ = false;

    H264DpbPic* cur_ = nullptr;
    H264DpbHooks hooks_;

    H264DpbPic* allocate_picture(int frame_num);
    void release_picture(H264DpbPic* pic);
    H264DpbPic* find_short_ref(int frame_num, int* index);
    void erase_short_ref(int index);
    H264DpbPic* drop_short_ref(int frame_num, uint32_t refmask);
    H264DpbPic* drop_long_ref(int index, uint32_t refmask);
    void clear_all_refs();
    bool apply_marking(const H264Sps& sps, const H264SliceHeader& first,
                       bool force_sliding = false);
    void sliding_window_marking(const H264Sps& sps);
    bool compute_poc(const H264Sps& sps, const H264SliceHeader& first,
                     int* field_poc);
    void queue_output(const H264Sps& sps);
    int build_initial_list(RefPtr* list, int list_len, H264DpbPic** input,
                           int input_len, bool is_long);
    int append_poc_sorted(H264DpbPic** sorted, H264DpbPic** source, int len,
                          int limit, bool reverse);
    bool apply_list_modification(const H264Sps& sps,
                                 const H264SliceHeader& sl,
                                 RefPtr (*lists)[kMaxList], int list);
    void fill_ref_entry(H264RefEntry* dst, const H264DpbPic* pic);
    void release_orphan_slots(H264DpbPic* keep);
};

} // namespace parse
} // namespace ucodec

#endif
