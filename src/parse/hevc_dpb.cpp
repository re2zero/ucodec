// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC DPB, RPS and output policy from ITU-T Rec. H.265.
 * See hevc_dpb.h for the clause map and the missing-reference policy. */
#include "hevc_dpb.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ucodec {
namespace parse {

namespace {

bool dpb_debug_enabled() {
    static const bool enabled = ::getenv("UCODEC_HEVC_DPB_DBG") != nullptr;
    return enabled;
}

constexpr int kNoPoc = 0x7fffffff;

} // namespace

void HevcDpb::reset(const HevcDpbHooks& hooks) {
    destroy();
    hooks_ = hooks;
    /* The sequence counters persist across pool rebuilds: the slice
     * header path bumps them explicitly. */
}

void HevcDpb::destroy() {
    for (HevcDpbPic& pic : dpb_) {
        if (pic.alive && pic.slot >= 0 && hooks_.release)
            hooks_.release(hooks_.user, pic.slot);
        pic = HevcDpbPic{};
    }
    for (RpsList& list : rps_) list = RpsList{};
    ready_.clear();
    cur_ = nullptr;
    prev_ref_slot_ = -1;
}

/* 8.3.2/8.3.3: drop the requested marks; the surface leaves when the
 * last mark is gone. */
void HevcDpb::unref_picture(HevcDpbPic* pic, uint32_t flags) {
    if (dpb_debug_enabled() &&
        (pic->flags & flags & HEVC_FRAME_FLAG_OUTPUT)) {
        fprintf(stderr, "[dpb] unref OUTPUT poc=%d pts=%lld flags=%u\n",
                pic->poc, static_cast<long long>(pic->pts), pic->flags);
    }
    pic->flags &= ~flags;
    if (pic->flags) return;
    if (pic->alive && pic->slot >= 0 && hooks_.release)
        hooks_.release(hooks_.user, pic->slot);
    pic->slot = -1;
    pic->alive = false;
    pic->held = false;
    pic->alias = false;
    pic->alias_slot = -1;
}

void HevcDpb::clear_refs() {
    for (HevcDpbPic& pic : dpb_) {
        unref_picture(&pic,
                      HEVC_FRAME_FLAG_SHORT_REF | HEVC_FRAME_FLAG_LONG_REF);
    }
}

void HevcDpb::flush_dpb() {
    for (HevcDpbPic& pic : dpb_) unref_picture(&pic, ~0u);
    for (RpsList& list : rps_) list = RpsList{};
    cur_ = nullptr;
}

/* A picture is either a short-term or a long-term reference. */
void HevcDpb::set_ref_flag(HevcDpbPic* pic, uint32_t flag) {
    pic->flags &= ~(HEVC_FRAME_FLAG_LONG_REF | HEVC_FRAME_FLAG_SHORT_REF);
    pic->flags |= flag;
}

HevcDpbPic* HevcDpb::allocate_picture(int poc, int sequence) {
    HevcDpbPic* pic = nullptr;
    for (HevcDpbPic& candidate : dpb_) {
        if (!candidate.alive && !candidate.held) {
            pic = &candidate;
            break;
        }
    }
    if (!pic) return nullptr;
    *pic = HevcDpbPic{};
    pic->poc = poc;
    pic->sequence = sequence;
    pic->slot = hooks_.alloc ? hooks_.alloc(hooks_.user) : -1;
    if (pic->slot < 0) return nullptr;
    pic->alive = true;
    return pic;
}

/* 8.3.2: find the picture with the given POC. With use_msb false only
 * the POC LSB is compared; the current picture is not a candidate. */
HevcDpbPic* HevcDpb::find_picture(int poc, bool use_msb,
                                  const HevcSps& sps) {
    const int mask = use_msb ? ~0 : (1 << sps.log2_max_poc_lsb) - 1;
    for (HevcDpbPic& pic : dpb_) {
        if (!pic.alive || pic.sequence != seq_decode_) continue;
        if ((pic.poc & mask) == poc && (use_msb || pic.poc != cur_->poc))
            return &pic;
    }
    return nullptr;
}

HevcDpbPic* HevcDpb::create_missing_picture(int poc) {
    HevcDpbPic* pic = allocate_picture(poc, kHevcSeqInvalid);
    if (!pic) return nullptr;
    if (dpb_debug_enabled())
        fprintf(stderr, "[dpb] missing-ref poc=%d slot=%d\n", poc,
                pic->slot);
    /* Repeat-previous concealment: borrow the previous reference's
     * surface instead of leaving a fresh surface undefined (the
     * documented deviation, DESIGN-ENGINES section 5.10). */
    if (prev_ref_slot_ >= 0) {
        if (hooks_.retain) hooks_.retain(hooks_.user, prev_ref_slot_);
        if (pic->slot >= 0 && hooks_.release)
            hooks_.release(hooks_.user, pic->slot);
        pic->slot = prev_ref_slot_;
        pic->alias = true;
        pic->alias_slot = prev_ref_slot_;
    }
    pic->flags = 0;
    return pic;
}

bool HevcDpb::add_candidate(HevcRpsType list_type, int poc, uint32_t flag,
                            bool use_msb, const HevcSps& sps) {
    HevcDpbPic* ref = find_picture(poc, use_msb, sps);
    RpsList& list = rps_[list_type];
    if (ref == cur_ || list.nb_refs >= kHevcMaxRefs)
        return false;
    if (!ref) {
        ref = create_missing_picture(poc);
        if (!ref) return false;
    }
    list.ref[list.nb_refs++] = ref;
    set_ref_flag(ref, flag);
    return true;
}

/* 8.3.2: distribute the short/long-term candidates into the five RPS
 * lists of the current picture and release the unused frames. */
bool HevcDpb::derive_rps(const HevcSps& sps, const HevcSliceHeader& sh,
                         bool is_idr) {
    if (is_idr) {
        /* An IDR picture has an empty short-term RPS. */
        rps_[ST_CURR_BEF].nb_refs = 0;
        rps_[ST_CURR_AFT].nb_refs = 0;
        return true;
    }
    const HevcStRps* short_rps =
        sh.short_term_ref_pic_set_sps_flag
            ? &sps.st_rps[sh.short_term_rps_idx]
            : &sh.slice_rps;
    if (!short_rps) {
        rps_[ST_CURR_BEF].nb_refs = 0;
        rps_[ST_CURR_AFT].nb_refs = 0;
        return true;
    }

    /* Missing pictures from the previous cycle live one picture. */
    for (HevcDpbPic& pic : dpb_) {
        if (pic.sequence == kHevcSeqInvalid) unref_picture(&pic, ~0u);
    }

    /* Clear the reference marks except on the current picture. */
    for (HevcDpbPic& pic : dpb_) {
        if (&pic == cur_) continue;
        set_ref_flag(&pic, 0);
    }
    for (RpsList& list : rps_) list.nb_refs = 0;

    for (int i = 0; i < short_rps->num_delta_pocs; ++i) {
        const int poc = cur_->poc + short_rps->delta_poc[i];
        HevcRpsType list;
        if (!short_rps->used[i])
            list = ST_FOLL;
        else if (i < short_rps->num_negative_pics)
            list = ST_CURR_BEF;
        else
            list = ST_CURR_AFT;
        if (!add_candidate(list, poc, HEVC_FRAME_FLAG_SHORT_REF,
                           /*use_msb=*/true, sps))
            return false;
    }
    for (int i = 0; i < sh.long_term_rps.nb_refs; ++i) {
        const int poc = sh.long_term_rps.poc[i];
        const HevcRpsType list =
            sh.long_term_rps.used[i] ? LT_CURR : LT_FOLL;
        if (!add_candidate(list, poc, HEVC_FRAME_FLAG_LONG_REF,
                           sh.long_term_rps.poc_msb_present[i] != 0, sps))
            return false;
    }

    /* Release every frame that is now unreferenced. Held entries keep
     * their slot until the caller delivers them. */
    for (HevcDpbPic& pic : dpb_) {
        if (&pic == cur_ || pic.held) continue;
        unref_picture(&pic, 0);
    }
    return true;
}

/* C.5.2.2 bumping: when the DPB is full, mark the smallest-POC output
 * picture(s) for immediate output. */
void HevcDpb::bump_pictures(const HevcSps& sps) {
    int dpb_count = 0;
    int min_poc = kNoPoc;
    for (HevcDpbPic& pic : dpb_) {
        if (pic.flags && pic.sequence == seq_output_ && &pic != cur_ &&
            pic.poc != cur_->poc)
            ++dpb_count;
    }
    if (dpb_count < sps.max_dec_pic_buffering[sps.max_sub_layers - 1])
        return;
    for (HevcDpbPic& pic : dpb_) {
        if (pic.flags && pic.sequence == seq_output_ && &pic != cur_ &&
            pic.poc != cur_->poc) {
            if (pic.flags == HEVC_FRAME_FLAG_OUTPUT && pic.poc < min_poc)
                min_poc = pic.poc;
        }
    }
    for (HevcDpbPic& pic : dpb_) {
        if ((pic.flags & HEVC_FRAME_FLAG_OUTPUT) &&
            pic.sequence == seq_output_ && &pic != cur_ &&
            pic.poc <= min_poc)
            pic.flags |= HEVC_FRAME_FLAG_BUMPING;
    }
}

void HevcDpb::deliver_picture(HevcDpbPic* pic) {
    if (dpb_debug_enabled())
        fprintf(stderr, "[dpb] emit poc=%d pts=%lld\n", pic->poc,
                static_cast<long long>(pic->pts));
    pic->held = true;
    ready_.push_back(pic);
    /* The held entry owns the slot until delivery. */
    pic->flags &= ~(HEVC_FRAME_FLAG_OUTPUT | HEVC_FRAME_FLAG_BUMPING);
}

/* C.5.2.2: output order and the reorder window. Returns 1 when a
 * picture was delivered, 0 otherwise. */
int HevcDpb::output_pictures(const HevcSps& sps, int flush,
                             bool irap_bump_pending, bool no_output_prior) {
    /* IRAP with NoRaslOutputFlag: the prior sequence's output frames
     * are bumped or dropped. */
    if (irap_bump_pending) {
        const uint32_t mask =
            HEVC_FRAME_FLAG_BUMPING | HEVC_FRAME_FLAG_OUTPUT;
        for (HevcDpbPic& pic : dpb_) {
            if ((pic.flags & mask) == HEVC_FRAME_FLAG_OUTPUT &&
                pic.sequence != seq_decode_) {
                if (dpb_debug_enabled()) {
                    fprintf(stderr, "[dpb] irap-no-rasl poc=%d %s\n",
                            pic.poc, no_output_prior ? "DROP" : "BUMP");
                }
                if (no_output_prior)
                    unref_picture(&pic, HEVC_FRAME_FLAG_OUTPUT);
                else
                    pic.flags |= HEVC_FRAME_FLAG_BUMPING;
            }
        }
    }

    do {
        int output_count = 0;
        int min_poc = kNoPoc;
        HevcDpbPic* min_pic = nullptr;
        for (HevcDpbPic& pic : dpb_) {
            if ((pic.flags & HEVC_FRAME_FLAG_OUTPUT) &&
                pic.sequence == seq_output_) {
                ++output_count;
                if (pic.poc < min_poc || output_count == 1) {
                    min_poc = pic.poc;
                    min_pic = &pic;
                }
            }
        }
        /* Wait until the reorder window is full (or the sequence
         * changes / the stream flushes). */
        if (!flush && seq_output_ == seq_decode_ &&
            output_count <=
                sps.num_reorder_pics[sps.max_sub_layers - 1])
            return 0;
        if (output_count) {
            deliver_picture(min_pic);
            return 1;
        }
        if (seq_output_ != seq_decode_)
            seq_output_ = (seq_output_ + 1) & kHevcSeqMask;
        else
            break;
    } while (true);
    return 0;
}

HevcDpbPic* HevcDpb::start_frame(const HevcSps& sps,
                                 const HevcSliceHeader& sh,
                                 const HevcSliceView& view, int64_t pts,
                                 bool no_rasl_output_flag) {
    /* Remember the previous reference for missing-ref aliasing. */
    prev_ref_slot_ = cur_ && cur_->alive ? cur_->slot : prev_ref_slot_;

    /* 8.3.2: a picture with an already-used POC is invalid. */
    for (HevcDpbPic& pic : dpb_) {
        if (pic.alive && pic.sequence == seq_decode_ && pic.poc == view.poc)
            return nullptr;
    }
    HevcDpbPic* pic = allocate_picture(view.poc, seq_decode_);
    if (!pic) return nullptr;
    cur_ = pic;
    pic->pts = pts;
    if (dpb_debug_enabled()) {
        fprintf(stderr, "[dpb] start poc=%d pts=%lld seq=%d\n", pic->poc,
                static_cast<long long>(pts), seq_decode_);
    }
    pic->flags = sh.pic_output_flag
                     ? (HEVC_FRAME_FLAG_OUTPUT | HEVC_FRAME_FLAG_SHORT_REF)
                     : HEVC_FRAME_FLAG_SHORT_REF;
    pic->key = hevc_is_irap(view.nal_type);

    if (!derive_rps(sps, sh, hevc_is_idr(view.nal_type))) {
        unref_picture(pic, ~0u);
        cur_ = nullptr;
        return nullptr;
    }
    if (!pic->key) bump_pictures(sps);
    output_pictures(sps, /*flush=*/0, pic->key && no_rasl_output_flag,
                    sh.no_output_of_prior_pics_flag == 1);
    return pic;
}

void HevcDpb::finish_frame(bool decode_ok) {
    if (!cur_) return;
    if (!decode_ok) unref_picture(cur_, ~0u);
    cur_ = nullptr;
}

/* 8.3.3/8.3.4: build one list from the RPS candidate lists, then
 * apply the slice's list modification. */
bool HevcDpb::build_slice_rpl(const HevcSliceHeader& sh,
                              HevcRefEntry out[2][kMaxRpl]) {
    for (int list = 0; list < 2; ++list)
        for (int i = 0; i < kMaxRpl; ++i) out[list][i] = HevcRefEntry{};
    const int list_count = sh.is_b() ? 2 : 1;
    if (!(rps_[ST_CURR_BEF].nb_refs + rps_[ST_CURR_AFT].nb_refs +
          rps_[LT_CURR].nb_refs))
        return false; /* no reference in the frame RPS */

    for (int list_idx = 0; list_idx < list_count; ++list_idx) {
        HevcRefEntry temporary[kMaxRpl];
        int count = 0;
        /* The specification order: before/after swap for L1, then the
         * long-term list. */
        const int candidates[3] = {
            list_idx ? ST_CURR_AFT : ST_CURR_BEF,
            list_idx ? ST_CURR_BEF : ST_CURR_AFT,
            LT_CURR,
        };
        while (count < sh.nb_refs[list_idx]) {
            bool added = false;
            for (int candidate = 0; candidate < 3; ++candidate) {
                const RpsList& rps = rps_[candidates[candidate]];
                for (int i = 0; i < rps.nb_refs && count < kMaxRpl; ++i) {
                    temporary[count].pic = rps.ref[i];
                    temporary[count].is_long_term = candidate == 2;
                    ++count;
                    added = true;
                }
            }
            if (!added) return false; /* no candidates left */
        }

        if (sh.rpl_modification_flag[list_idx]) {
            for (int i = 0; i < sh.nb_refs[list_idx]; ++i) {
                const int index = sh.list_entry_lx[list_idx][i];
                if (index >= count) return false;
                out[list_idx][i] = temporary[index];
            }
        } else {
            for (int i = 0; i < sh.nb_refs[list_idx]; ++i)
                out[list_idx][i] = temporary[i];
        }
    }
    return true;
}

HevcDpbPic* HevcDpb::pop_output() {
    if (ready_.empty()) return nullptr;
    HevcDpbPic* pic = ready_.front();
    ready_.erase(ready_.begin());
    pic->held = false;
    return pic;
}

void HevcDpb::drain() {
    /* Flush semantics: emit everything pending, sequence first (the
     * old sequence must drain before the new one starts) and minimum
     * POC within a sequence. */
    for (;;) {
        int output_count = 0;
        int min_poc = kNoPoc;
        HevcDpbPic* min_pic = nullptr;
        for (HevcDpbPic& pic : dpb_) {
            if ((pic.flags & HEVC_FRAME_FLAG_OUTPUT) &&
                pic.sequence == seq_output_) {
                ++output_count;
                if (pic.poc < min_poc || output_count == 1) {
                    min_poc = pic.poc;
                    min_pic = &pic;
                }
            }
        }
        if (!output_count) {
            if (seq_output_ == seq_decode_) break;
            seq_output_ = (seq_output_ + 1) & kHevcSeqMask;
            continue;
        }
        deliver_picture(min_pic);
    }
}

int HevcDpb::rps_type_of(const HevcDpbPic* pic) const {
    /* VA RPS type bits: BEFORE = 0x10, AFTER = 0x20, LT = 0x40, plus
     * the long-term marker 0x8. */
    const auto listed = [&](HevcRpsType type) {
        const RpsList& list = rps_[type];
        for (int i = 0; i < list.nb_refs; ++i) {
            if (list.ref[i] == pic) return true;
        }
        return false;
    };
    int bits = 0;
    if (listed(ST_CURR_BEF)) bits |= 0x10;
    if (listed(ST_CURR_AFT)) bits |= 0x20;
    if (listed(LT_CURR)) bits |= 0x40;
    if (pic->flags & HEVC_FRAME_FLAG_LONG_REF) bits |= 0x8;
    return bits;
}

} // namespace parse
} // namespace ucodec
