// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2012-2013 Guillaume Martres
// SPDX-FileCopyrightText: 2012-2013 Gildas Cocherel
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "hevc_dpb.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ucodec {
namespace parse {

static inline bool hevc_dpb_dbg() {
    static const bool on = ::getenv("UCODEC_HEVC_DPB_DBG") != nullptr;
    return on;
}

void HevcDpb::reset(const HevcDpbHooks& hooks) {
    destroy();
    hooks_ = hooks;
    /* the sequence counters persist across pool rebuilds (FFmpeg
     * bumps them explicitly in the slice-header path) */
}

void HevcDpb::destroy() {
    for (HevcDpbPic& p : dpb_) {
        if (p.alive && p.slot >= 0 && hooks_.release)
            hooks_.release(hooks_.user, p.slot);
        p = HevcDpbPic{};
    }
    for (RpsList& l : rps_) l = RpsList{};
    ready_.clear();
    cur_ = nullptr;
    prev_ref_slot_ = -1;
}

void HevcDpb::unref_pic(HevcDpbPic* pic, uint32_t flags) {
    if (hevc_dpb_dbg() && (pic->flags & flags & HEVC_FRAME_FLAG_OUTPUT))
        fprintf(stderr, "[dpb] unref OUTPUT poc=%d pts=%lld flags=%u\n",
                pic->poc, (long long)pic->pts, pic->flags);
    pic->flags &= ~flags;
    if (pic->flags) return;
    /* no flags left: release the surface (FFmpeg ff_hevc_unref_frame
     * all-flags shape) */
    if (pic->alive && pic->slot >= 0 && hooks_.release)
        hooks_.release(hooks_.user, pic->slot);
    pic->slot = -1;
    pic->alive = false;
    pic->held = false;
    pic->alias = false;
    pic->alias_slot = -1;
}

void HevcDpb::clear_refs() {
    for (HevcDpbPic& p : dpb_)
        unref_pic(&p, HEVC_FRAME_FLAG_SHORT_REF | HEVC_FRAME_FLAG_LONG_REF);
}

void HevcDpb::flush_dpb() {
    for (HevcDpbPic& p : dpb_) unref_pic(&p, ~0u);
    for (RpsList& l : rps_) l = RpsList{};
    cur_ = nullptr;
}

void HevcDpb::mark_ref(HevcDpbPic* pic, uint32_t flag) {
    pic->flags &= ~(HEVC_FRAME_FLAG_LONG_REF | HEVC_FRAME_FLAG_SHORT_REF);
    pic->flags |= flag;
}

HevcDpbPic* HevcDpb::alloc_pic(int poc, int sequence) {
    HevcDpbPic* pic = nullptr;
    for (HevcDpbPic& p : dpb_) {
        if (!p.alive && !p.held) {
            pic = &p;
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

HevcDpbPic* HevcDpb::find_ref_idx(int poc, bool use_msb,
                                  const HevcSps& sps) {
    const int mask = use_msb ? ~0 : (1 << sps.log2_max_poc_lsb) - 1;
    for (HevcDpbPic& p : dpb_) {
        if (p.alive && p.sequence == seq_decode_) {
            if ((p.poc & mask) == poc && (use_msb || p.poc != cur_->poc))
                return &p;
        }
    }
    return nullptr;
}

HevcDpbPic* HevcDpb::generate_missing_ref(int poc) {
    HevcDpbPic* pic = alloc_pic(poc, kHevcSeqInvalid);
    if (!pic) return nullptr;
    if (hevc_dpb_dbg())
        fprintf(stderr, "[dpb] missing-ref poc=%d slot=%d\n", poc,
                pic->slot);
    /* alias the previous reference's surface (repeat-previous
     * concealment; FFmpeg leaves the fresh surface undefined under
     * hwaccel - documented deviation, section 5.10 policy) */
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

bool HevcDpb::add_candidate_ref(HevcRpsType list_type, int poc,
                                uint32_t flag, bool use_msb,
                                const HevcSps& sps) {
    HevcDpbPic* ref = find_ref_idx(poc, use_msb, sps);
    RpsList& list = rps_[list_type];
    if (ref == cur_ || list.nb_refs >= kHevcMaxRefs)
        return false; /* FFmpeg INVALIDDATA shape */
    if (!ref) {
        ref = generate_missing_ref(poc);
        if (!ref) return false;
    }
    list.ref[list.nb_refs++] = ref;
    mark_ref(ref, flag);
    return true;
}

/* ff_hevc_frame_rps: clear marks, distribute the ST/LT candidates
 * into the five lists, release the unused. */
bool HevcDpb::frame_rps(const HevcSps& sps, const HevcSliceHeader& sh,
                        bool is_idr) {
    if (is_idr) {
        /* FFmpeg: short_rps == NULL -> empty BEF/AFT lists */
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

    /* release last cycle's missing refs */
    for (HevcDpbPic& p : dpb_)
        if (p.sequence == kHevcSeqInvalid) unref_pic(&p, ~0u);

    /* clear reference flags on all frames except the current one */
    for (HevcDpbPic& p : dpb_) {
        if (&p == cur_) continue;
        mark_ref(&p, 0);
    }
    for (RpsList& l : rps_) l.nb_refs = 0;

    for (int i = 0; i < short_rps->num_delta_pocs; ++i) {
        const int poc = cur_->poc + short_rps->delta_poc[i];
        HevcRpsType list;
        if (!short_rps->used[i])
            list = ST_FOLL;
        else if (i < short_rps->num_negative_pics)
            list = ST_CURR_BEF;
        else
            list = ST_CURR_AFT;
        if (!add_candidate_ref(list, poc, HEVC_FRAME_FLAG_SHORT_REF,
                               /*use_msb=*/true, sps))
            return false;
    }
    for (int i = 0; i < sh.long_term_rps.nb_refs; ++i) {
        const int poc = sh.long_term_rps.poc[i];
        const HevcRpsType list =
            sh.long_term_rps.used[i] ? LT_CURR : LT_FOLL;
        if (!add_candidate_ref(list, poc, HEVC_FRAME_FLAG_LONG_REF,
                               sh.long_term_rps.poc_msb_present[i] != 0,
                               sps))
            return false;
    }

    /* release any frames that are now unused (FFmpeg fail-tail);
     * held entries stay - the output ref owns their slot until
     * delivery */
    for (HevcDpbPic& p : dpb_) {
        if (&p == cur_ || p.held) continue;
        unref_pic(&p, 0);
    }
    return true;
}

void HevcDpb::bump_frame(const HevcSps& sps) {
    int dpb = 0;
    int min_poc = 0x7fffffff;
    for (HevcDpbPic& p : dpb_) {
        if (p.flags && p.sequence == seq_output_ && &p != cur_ &&
            p.poc != cur_->poc)
            ++dpb;
    }
    if (dpb < sps.max_dec_pic_buffering[sps.max_sub_layers - 1])
        return;
    for (HevcDpbPic& p : dpb_) {
        if (p.flags && p.sequence == seq_output_ && &p != cur_ &&
            p.poc != cur_->poc) {
            /* FFmpeg exact-equality shape (refs excluded here) */
            if (p.flags == HEVC_FRAME_FLAG_OUTPUT && p.poc < min_poc)
                min_poc = p.poc;
        }
    }
    for (HevcDpbPic& p : dpb_) {
        if ((p.flags & HEVC_FRAME_FLAG_OUTPUT) &&
            p.sequence == seq_output_ && &p != cur_ &&
            p.poc <= min_poc)
            p.flags |= HEVC_FRAME_FLAG_BUMPING;
    }
}

void HevcDpb::emit(HevcDpbPic* pic) {
    if (hevc_dpb_dbg())
        fprintf(stderr, "[dpb] emit poc=%d pts=%lld\n", pic->poc,
                (long long)pic->pts);
    pic->held = true;
    ready_.push_back(pic);
    /* the held entry OWNS the slot now (FFmpeg's av_frame_ref keeps
     * the surface alive after the DPB drops OUTPUT) - only the flags
     * go; the slot releases at delivery through the normal unref
     * paths (held entries are skipped there) */
    pic->flags &= ~(HEVC_FRAME_FLAG_OUTPUT | HEVC_FRAME_FLAG_BUMPING);
}

int HevcDpb::output_frame(const HevcSps& sps, int flush,
                          bool irap_bump_pending, bool no_output_prior) {
    /* IRAP with no-RASL output: bump (or drop) prior-sequence output
     * frames (FFmpeg head branch). */
    if (irap_bump_pending) {
        const uint32_t mask =
            HEVC_FRAME_FLAG_BUMPING | HEVC_FRAME_FLAG_OUTPUT;
        for (HevcDpbPic& p : dpb_) {
            if ((p.flags & mask) == HEVC_FRAME_FLAG_OUTPUT &&
                p.sequence != seq_decode_) {
                if (hevc_dpb_dbg())
                    fprintf(stderr,
                            "[dpb] irap-no-rasl poc=%d %s\n", p.poc,
                            no_output_prior ? "DROP" : "BUMP");
                if (no_output_prior)
                    unref_pic(&p, HEVC_FRAME_FLAG_OUTPUT);
                else
                    p.flags |= HEVC_FRAME_FLAG_BUMPING;
            }
        }
    }

    do {
        int nb_output = 0;
        int min_poc = 0x7fffffff;
        HevcDpbPic* min_pic = nullptr;
        for (HevcDpbPic& p : dpb_) {
            if ((p.flags & HEVC_FRAME_FLAG_OUTPUT) &&
                p.sequence == seq_output_) {
                ++nb_output;
                if (p.poc < min_poc || nb_output == 1) {
                    min_poc = p.poc;
                    min_pic = &p;
                }
            }
        }
        /* wait for more frames before output */
        if (!flush && seq_output_ == seq_decode_ &&
            nb_output <= sps.num_reorder_pics[sps.max_sub_layers - 1])
            return 0;
        if (nb_output) {
            emit(min_pic);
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
    /* remember the previous reference for missing-ref aliasing */
    prev_ref_slot_ = cur_ && cur_->alive ? cur_->slot : prev_ref_slot_;

    /* duplicate POC check (FFmpeg set_new_ref) */
    for (HevcDpbPic& p : dpb_) {
        if (p.alive && p.sequence == seq_decode_ && p.poc == view.poc)
            return nullptr;
    }
    HevcDpbPic* pic = alloc_pic(view.poc, seq_decode_);
    if (!pic) return nullptr;
    cur_ = pic;
    pic->pts = pts;
    if (hevc_dpb_dbg())
        fprintf(stderr, "[dpb] start poc=%d pts=%lld seq=%d\n", pic->poc,
                (long long)pts, seq_decode_);
    if (sh.pic_output_flag)
        pic->flags = HEVC_FRAME_FLAG_OUTPUT | HEVC_FRAME_FLAG_SHORT_REF;
    else
        pic->flags = HEVC_FRAME_FLAG_SHORT_REF;
    pic->key = hevc_is_irap(view.nal_type);

    if (!frame_rps(sps, sh, hevc_is_idr(view.nal_type))) {
        unref_pic(pic, ~0u);
        cur_ = nullptr;
        return nullptr;
    }
    if (!pic->key) bump_frame(sps);
    output_frame(sps, /*flush=*/0, pic->key && no_rasl_output_flag,
                 sh.no_output_of_prior_pics_flag == 1);
    return pic;
}

void HevcDpb::finish_frame(bool decode_ok) {
    if (!cur_) return;
    if (!decode_ok) unref_pic(cur_, ~0u);
    cur_ = nullptr;
}

bool HevcDpb::build_slice_rpl(const HevcSliceHeader& sh,
                              HevcRefEntry out[2][kMaxRpl]) {
    for (int l = 0; l < 2; ++l)
        for (int k = 0; k < kMaxRpl; ++k) out[l][k] = HevcRefEntry{};
    const int nb_list = sh.is_b() ? 2 : 1;
    if (!(rps_[ST_CURR_BEF].nb_refs + rps_[ST_CURR_AFT].nb_refs +
          rps_[LT_CURR].nb_refs))
        return false; /* zero refs in the frame RPS */

    for (int list_idx = 0; list_idx < nb_list; ++list_idx) {
        HevcRefEntry tmp[kMaxRpl];
        int tmp_nb = 0;
        const int cand[3] = {list_idx ? ST_CURR_AFT : ST_CURR_BEF,
                             list_idx ? ST_CURR_BEF : ST_CURR_AFT,
                             LT_CURR};
        while (tmp_nb < sh.nb_refs[list_idx]) {
            bool added = false;
            for (int i = 0; i < 3; ++i) {
                const RpsList& rps = rps_[cand[i]];
                for (int j = 0; j < rps.nb_refs && tmp_nb < kMaxRpl; ++j) {
                    tmp[tmp_nb].pic = rps.ref[j];
                    tmp[tmp_nb].is_long_term = i == 2;
                    ++tmp_nb;
                    added = true;
                }
            }
            if (!added) return false; /* no candidates: impossible */
        }

        if (sh.rpl_modification_flag[list_idx]) {
            for (int i = 0; i < sh.nb_refs[list_idx]; ++i) {
                const int idx = sh.list_entry_lx[list_idx][i];
                if (idx >= tmp_nb) return false; /* invalid ref index */
                out[list_idx][i] = tmp[idx];
            }
        } else {
            for (int i = 0; i < sh.nb_refs[list_idx]; ++i)
                out[list_idx][i] = tmp[i];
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
    /* flush=1 semantics: emit everything pending in the FFmpeg order -
     * sequence first (seq_output catches up to seq_decode), min POC
     * within a sequence. E5d: the trailing stable_sort by POC broke
     * that shape on multi-join streams (NUT_A_ericsson's tail emitted
     * the new sequence's pictures before the old sequence's, while the
     * reference interleaves sequence order first). */
    for (;;) {
        int nb_output = 0;
        int min_poc = 0x7fffffff;
        HevcDpbPic* min_pic = nullptr;
        for (HevcDpbPic& p : dpb_) {
            if ((p.flags & HEVC_FRAME_FLAG_OUTPUT) &&
                p.sequence == seq_output_) {
                ++nb_output;
                if (p.poc < min_poc || nb_output == 1) {
                    min_poc = p.poc;
                    min_pic = &p;
                }
            }
        }
        if (!nb_output) {
            if (seq_output_ == seq_decode_) break;
            seq_output_ = (seq_output_ + 1) & kHevcSeqMask;
            continue;
        }
        emit(min_pic);
    }
}

int HevcDpb::rps_type_of(const HevcDpbPic* pic) const {
    /* VA rps-type bits: BEFORE=0x10, AFTER=0x20, LT=0x40, plus the
     * long-term reference marker (FFmpeg fill_vaapi_pic shape). */
    const auto in = [&](HevcRpsType t) {
        const RpsList& l = rps_[t];
        for (int i = 0; i < l.nb_refs; ++i)
            if (l.ref[i] == pic) return true;
        return false;
    };
    int bits = 0;
    if (in(ST_CURR_BEF)) bits |= 0x10;
    if (in(ST_CURR_AFT)) bits |= 0x20;
    if (in(LT_CURR)) bits |= 0x40;
    if (pic->flags & HEVC_FRAME_FLAG_LONG_REF) bits |= 0x8;
    return bits;
}

} // namespace parse
} // namespace ucodec
