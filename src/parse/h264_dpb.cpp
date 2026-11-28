// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2003 Michael Niedermayer
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "h264_dpb.h"

#include <algorithm>

namespace ucodec {
namespace parse {

namespace {
constexpr int kIntMax = 0x7fffffff;
constexpr int kIntMin = -0x7fffffff;
} // namespace

void H264Dpb::reset(const H264Sps& sps, const H264DpbHooks& hooks) {
    destroy();
    hooks_ = hooks;
    poc_ = PocState{};
    for (int& p : last_pocs_) p = kIntMin;
    next_outputed_poc_ = kIntMin;
    has_b_frames_ = 0;
    bitstream_restriction_ = sps.bitstream_restriction_flag != 0;
    if (bitstream_restriction_)
        has_b_frames_ = std::max(has_b_frames_, sps.num_reorder_frames);
    frame_recovered_idr_ = false;
    mmco_reset_seen_ = false;
    cur_ = nullptr;
}

void H264Dpb::destroy() {
    for (int i = 0; i < kMaxDpb; ++i) {
        H264DpbPic& p = dpb_[i];
        if (p.slot >= 0 && hooks_.release) hooks_.release(hooks_.user, p.slot);
        p = H264DpbPic{};
    }
    short_ref_count_ = 0;
    long_ref_count_ = 0;
    delayed_count_ = 0;
    ready_.clear();
    cur_ = nullptr;
}

H264DpbPic* H264Dpb::alloc_pic(const H264Sps&, int frame_num) {
    H264DpbPic* pic = nullptr;
    for (H264DpbPic& p : dpb_) {
        if (p.slot < 0 && !p.in_queue && !p.is_ref && !p.emitted) {
            pic = &p;
            break;
        }
    }
    if (!pic) return nullptr;
    *pic = H264DpbPic{};
    pic->frame_num = frame_num;
    pic->field_poc[0] = pic->field_poc[1] = kIntMax;
    pic->slot = hooks_.alloc ? hooks_.alloc(hooks_.user) : -1;
    if (pic->slot < 0) return nullptr;
    return pic;
}

/* Non-referenced and already-emitted entries give their slot back. */
void H264Dpb::free_pic(H264DpbPic* pic) {
    if (pic->slot >= 0) {
        if (hooks_.release) hooks_.release(hooks_.user, pic->slot);
        pic->slot = -1;
    }
    pic->is_ref = false;
    pic->in_queue = false;
    pic->emitted = false;
    pic->held = false;
    pic->nonexisting = false;
    pic->alias = false;
    pic->alias_slot = -1;
}

void H264Dpb::release_unused(H264DpbPic* keep) {
    for (H264DpbPic& p : dpb_) {
        if (&p == keep) continue;
        if (p.slot < 0) continue;
        if (!p.is_ref && !p.in_queue && !p.held) free_pic(&p);
    }
}

H264DpbPic* H264Dpb::find_short(int frame_num, int* idx) {
    for (int i = 0; i < short_ref_count_; ++i) {
        if (short_ref_[i]->frame_num == frame_num) {
            *idx = i;
            return short_ref_[i];
        }
    }
    return nullptr;
}

void H264Dpb::remove_short_at_index(int i) {
    short_ref_[i] = nullptr;
    if (--short_ref_count_ > 0 && i < short_ref_count_)
        std::memmove(&short_ref_[i], &short_ref_[i + 1],
                     sizeof(H264DpbPic*) * static_cast<size_t>(
                                                short_ref_count_ - i));
}

H264DpbPic* H264Dpb::remove_short(int frame_num, uint32_t refmask) {
    int i = 0;
    H264DpbPic* pic = find_short(frame_num, &i);
    if (!pic) return nullptr;
    pic->is_ref = pic->is_ref && refmask != 0; /* frame refs: all-or-none */
    if (!pic->is_ref) remove_short_at_index(i);
    return pic;
}

H264DpbPic* H264Dpb::remove_long(int i, uint32_t refmask) {
    H264DpbPic* pic = long_ref_[i];
    if (!pic) return nullptr;
    pic->is_ref = pic->is_ref && refmask != 0;
    if (!pic->is_ref) {
        pic->long_ref = false;
        long_ref_[i] = nullptr;
        --long_ref_count_;
    }
    return pic;
}

void H264Dpb::remove_all_refs() {
    while (short_ref_count_) remove_short(short_ref_[0]->frame_num, 0);
    for (int i = 0; i < 16; ++i)
        if (long_ref_[i]) remove_long(i, 0);
    long_ref_count_ = 0;
}

void H264Dpb::generate_sliding_window_mmcos(const H264Sps& sps) {
    if (short_ref_count_ &&
        long_ref_count_ + short_ref_count_ >= sps.ref_frame_count) {
        /* Slide out the oldest short-term ref. */
        remove_short(short_ref_[short_ref_count_ - 1]->frame_num, 0);
    }
}

bool H264Dpb::execute_ref_marking(const H264Sps& sps,
                                  const H264SliceHeader& first,
                                  bool force_sliding) {
    bool current_ref_assigned = false;
    bool err = false;

    /* The mmco op list applies only when the stream declared explicit
     * marking (or the IDR long-term flag); fillers force the sliding
     * window (FFmpeg sets explicit_ref_marking = 0 for them). */
    const bool use_mmco = !force_sliding && first.explicit_ref_marking;

    if (first.idr_flag && !force_sliding && first.idr_long_term) {
        /* IDR long-term: assign current to long-term index 0. */
        if (short_ref_count_ && short_ref_[0] == cur_)
            remove_short_at_index(0);
        if (long_ref_[0] && long_ref_[0] != cur_) remove_long(0, 0);
        if (long_ref_[0] != cur_) {
            long_ref_[0] = cur_;
            cur_->long_ref = true;
            cur_->pic_id = 0;
            ++long_ref_count_;
        }
        cur_->is_ref = true;
        current_ref_assigned = true;
    } else if (!use_mmco) {
        generate_sliding_window_mmcos(sps);
    } else {
        for (int i = 0; i < first.nb_mmco; ++i) {
            const H264SliceHeader::Mmco& m = first.mmco[i];
            H264DpbPic* pic = nullptr;
            int j = 0;
            if (m.op == H264_MMCO_SHORT2UNUSED ||
                m.op == H264_MMCO_SHORT2LONG) {
                pic = find_short(m.short_pic_num, &j);
                if (!pic) {
                    if (m.op != H264_MMCO_SHORT2LONG ||
                        !long_ref_[m.long_arg] ||
                        long_ref_[m.long_arg]->frame_num !=
                            m.short_pic_num)
                        err = true; /* unref short failure (FFmpeg logs) */
                    continue;
                }
            }
            switch (m.op) {
            case H264_MMCO_SHORT2UNUSED:
                remove_short(m.short_pic_num, 0);
                break;
            case H264_MMCO_SHORT2LONG:
                if (long_ref_[m.long_arg] != pic) remove_long(m.long_arg, 0);
                remove_short_at_index(j);
                long_ref_[m.long_arg] = pic;
                if (pic) {
                    pic->long_ref = true;
                    ++long_ref_count_;
                }
                break;
            case H264_MMCO_LONG2UNUSED:
                remove_long(m.long_arg, 0);
                break;
            case H264_MMCO_LONG:
                if (short_ref_count_ && short_ref_[0] == cur_)
                    remove_short_at_index(0);
                if (cur_->long_ref) {
                    for (j = 0; j < 16; ++j)
                        if (long_ref_[j] == cur_) remove_long(j, 0);
                }
                if (long_ref_[m.long_arg] != cur_) {
                    if (long_ref_[m.long_arg]) remove_long(m.long_arg, 0);
                    long_ref_[m.long_arg] = cur_;
                    cur_->long_ref = true;
                    ++long_ref_count_;
                }
                cur_->is_ref = true;
                current_ref_assigned = true;
                break;
            case H264_MMCO_SET_MAX_LONG:
                for (j = m.long_arg; j < 16; ++j)
                    if (long_ref_[j]) remove_long(j, 0);
                break;
            case H264_MMCO_RESET:
                remove_all_refs();
                poc_.frame_num = 0;
                cur_->frame_num = 0;
                mmco_reset_seen_ = true;
                cur_->mmco_reset_flag = true;
                for (int& p : last_pocs_) p = kIntMin;
                break;
            default:
                err = true;
                break;
            }
        }
    }

    if (!current_ref_assigned) {
        /* Frame pictures: insert the current picture as short_ref[0]
         * (newest first, FFmpeg shape). Fillers take this path too -
         * the gap loop runs marking unconditionally, so gap fillers
         * become short-term references exactly like FFmpeg. */
        if (short_ref_count_)
            std::memmove(&short_ref_[1], &short_ref_[0],
                         sizeof(H264DpbPic*) *
                             static_cast<size_t>(short_ref_count_));
        short_ref_[0] = cur_;
        ++short_ref_count_;
        cur_->is_ref = true;
    }

    if (long_ref_count_ + short_ref_count_ > std::max(sps.ref_frame_count,
                                                      1)) {
        /* Too many refs (corrupt stream): drop one. */
        err = true;
        if (long_ref_count_ && !short_ref_count_) {
            for (int i = 0; i < 16; ++i)
                if (long_ref_[i]) {
                    remove_long(i, 0);
                    break;
                }
        } else if (short_ref_count_) {
            remove_short(short_ref_[short_ref_count_ - 1]->frame_num, 0);
        }
    }

    /* Stale invalid-gap refs expire once far enough behind (FFmpeg). */
    for (int i = 0; i < short_ref_count_; ++i) {
        H264DpbPic* pic = short_ref_[i];
        if (pic->invalid_gap) {
            const int max = 1 << sps.log2_max_frame_num;
            const int d = (cur_->frame_num - pic->frame_num) & (max - 1);
            if (d > sps.ref_frame_count) {
                remove_short(pic->frame_num, 0);
                --i;
            }
        }
    }
    return !err;
}

bool H264Dpb::init_poc(const H264Sps& sps, const H264SliceHeader& first,
                       int* field_poc) {
    const int max_frame_num = 1 << sps.log2_max_frame_num;
    poc_.frame_num_offset = poc_.prev_frame_num_offset;
    if (poc_.frame_num < poc_.prev_frame_num)
        poc_.frame_num_offset += max_frame_num;

    if (sps.poc_type == 0) {
        const int max_poc_lsb = 1 << sps.log2_max_poc_lsb;
        if (poc_.prev_poc_lsb < 0) poc_.prev_poc_lsb = poc_.poc_lsb;
        if (poc_.poc_lsb < poc_.prev_poc_lsb &&
            poc_.prev_poc_lsb - poc_.poc_lsb >= max_poc_lsb / 2)
            poc_.poc_msb = poc_.prev_poc_msb + max_poc_lsb;
        else if (poc_.poc_lsb > poc_.prev_poc_lsb &&
                 poc_.prev_poc_lsb - poc_.poc_lsb < -max_poc_lsb / 2)
            poc_.poc_msb = poc_.prev_poc_msb - max_poc_lsb;
        else
            poc_.poc_msb = poc_.prev_poc_msb;
        field_poc[0] = field_poc[1] = poc_.poc_msb + poc_.poc_lsb;
        field_poc[1] += poc_.delta_poc_bottom; /* frames only */
    } else if (sps.poc_type == 1) {
        int abs_frame_num = 0;
        if (sps.poc_cycle_length != 0)
            abs_frame_num = poc_.frame_num_offset + poc_.frame_num;
        if (!first.nal_ref_idc && abs_frame_num > 0) --abs_frame_num;

        int expected_delta_per_poc_cycle = 0;
        for (int i = 0; i < sps.poc_cycle_length; ++i)
            expected_delta_per_poc_cycle += sps.offset_for_ref_frame[i];

        int expectedpoc = 0;
        if (abs_frame_num > 0) {
            const int cycle_cnt = (abs_frame_num - 1) / sps.poc_cycle_length;
            const int in_cycle = (abs_frame_num - 1) % sps.poc_cycle_length;
            expectedpoc = cycle_cnt * expected_delta_per_poc_cycle;
            for (int i = 0; i <= in_cycle; ++i)
                expectedpoc += sps.offset_for_ref_frame[i];
        }
        if (!first.nal_ref_idc)
            expectedpoc += sps.offset_for_non_ref_pic;

        field_poc[0] = expectedpoc + poc_.delta_poc[0];
        field_poc[1] = field_poc[0] + sps.offset_for_top_to_bottom_field;
        field_poc[1] += poc_.delta_poc[1]; /* frames only */
    } else { /* poc_type == 2 */
        int p = 2 * (poc_.frame_num_offset + poc_.frame_num);
        if (!first.nal_ref_idc) --p;
        field_poc[0] = field_poc[1] = p;
    }
    return field_poc[0] != kIntMax && field_poc[1] != kIntMax;
}

void H264Dpb::select_output_frame(const H264Sps& sps) {
    H264DpbPic* cur = cur_;
    if (!cur) return;
    cur->mmco_reset_flag = cur->mmco_reset_flag || mmco_reset_seen_;
    mmco_reset_seen_ = false;

    if (sps.bitstream_restriction_flag)
        has_b_frames_ = std::max(has_b_frames_, sps.num_reorder_frames);

    /* last_pocs insertion sort (FFmpeg): the position where cur's POC
     * lands estimates the out-of-order depth. */
    int i = 0;
    for (i = 0;; ++i) {
        if (i == 16 || cur->poc < last_pocs_[i]) {
            if (i) last_pocs_[i - 1] = cur->poc;
            break;
        } else if (i) {
            last_pocs_[i - 1] = last_pocs_[i];
        }
    }
    int out_of_order = 16 - i;
    if (cur->is_b_type ||
        (last_pocs_[14] > kIntMin && last_pocs_[15] - last_pocs_[14] > 2))
        out_of_order = std::max(out_of_order, 1);
    if (out_of_order == 16) { /* POC went backwards hard: reset */
        for (i = 1; i < 16; ++i) last_pocs_[i] = kIntMin;
        last_pocs_[0] = cur->poc;
        cur->mmco_reset_flag = true;
    } else if (has_b_frames_ < out_of_order &&
               !sps.bitstream_restriction_flag) {
        has_b_frames_ = out_of_order;
    }

    if (delayed_count_ >= kMaxDelayed) {
        /* Safety valve (cannot fire under a legal delay window): emit
         * the oldest queued frame so the stream keeps flowing. */
        delayed_[0]->in_queue = false;
        delayed_[0]->emitted = true;
        ready_.push_back(delayed_[0]);
        for (i = 0; i + 1 < delayed_count_; ++i)
            delayed_[i] = delayed_[i + 1];
        --delayed_count_;
    }
    delayed_[delayed_count_++] = cur;
    cur->in_queue = true;
    const int pics = delayed_count_; /* FFmpeg counts after the push */

    H264DpbPic* out = delayed_[0];
    int out_idx = 0;
    for (i = 1; i < pics && !delayed_[i]->key &&
                !delayed_[i]->mmco_reset_flag;
         ++i)
        if (delayed_[i]->poc < out->poc) {
            out = delayed_[i];
            out_idx = i;
        }
    /* A key picture (IDR) or an MMCO5 reset anchors a new display
     * sequence: POC restarts at 0 for it, so the previous sequence's
     * last output POC says nothing about it. The historic gate only
     * looked at delayed_[0] and only when no B-frames were in play,
     * which misses the cross-parameter-set join: a fresh segment's IDR
     * is often the *only* queued picture (the old segment's delay was
     * drained), so without this re-anchor the IDR itself is classified
     * out of order and dropped - and so is every following picture
     * until its POC climbs past the old value. Measured 2026-11-26 on a
     * va-encoder segment joined with an x264 recording segment: 11 of
     * 20 pictures delivered (TD-29, closed 2026-11-26); FFmpeg
     * decodes 20. */
    if ((cur->key || cur->mmco_reset_flag) && has_b_frames_ == 0)
        next_outputed_poc_ = kIntMin;
    else if ((cur->key || cur->mmco_reset_flag) &&
             cur->poc < next_outputed_poc_)
        next_outputed_poc_ = kIntMin;

    const bool ooo = out->poc < next_outputed_poc_;
    if (ooo || pics > has_b_frames_) {
        for (i = out_idx; i + 1 < delayed_count_; ++i)
            delayed_[i] = delayed_[i + 1];
        --delayed_count_;
        out->in_queue = false;
    }
    if (!ooo && pics > has_b_frames_) {
        if (out_idx == 0 && delayed_count_ > 0 &&
            (delayed_[0]->key || delayed_[0]->mmco_reset_flag))
            next_outputed_poc_ = kIntMin;
        else
            next_outputed_poc_ = out->poc;
        out->recovered = out->recovered || frame_recovered_idr_;
        out->emitted = true;
        if (out->recovered) {
            out->held = true;
            ready_.push_back(out);
        }
        /* Unrecovered: silently dropped (FFmpeg's no-OUTPUT_CORRUPT
         * shape - the frame leaves the queue without emitting). */
    }
}

H264DpbPic* H264Dpb::pop_output() {
    if (ready_.empty()) return nullptr;
    H264DpbPic* pic = ready_.front();
    ready_.erase(ready_.begin());
    /* The caller delivers synchronously (download/export inside the
     * decode call); after this point the entry may recycle. */
    pic->held = false;
    return pic;
}

void H264Dpb::drain() {
    /* FFmpeg flush: everything queued becomes an output candidate in
     * POC order; unrecovered frames stay dropped. */
    for (int i = 0; i < delayed_count_; ++i) {
        H264DpbPic* pic = delayed_[i];
        pic->in_queue = false;
        pic->emitted = true;
        if (pic->recovered || frame_recovered_idr_) {
            pic->held = true;
            ready_.push_back(pic);
        }
    }
    delayed_count_ = 0;
    std::stable_sort(ready_.begin(), ready_.end(),
                     [](const H264DpbPic* a, const H264DpbPic* b) {
                         return a->poc < b->poc;
                     });
}

H264DpbPic* H264Dpb::start_frame(const H264Sps& sps,
                                 const H264SliceHeader& first) {
    if (first.idr_flag) {
        /* FFmpeg idr(): an IDR starts a new coded video sequence. Drop
         * the reference lists - their pictures all precede the IDR in
         * display order - and reset the frame_num/POC continuity state.
         * The reset is what keeps the gap logic below from seeing the
         * previous sequence's last frame_num (e.g. 3) against the IDR's
         * 0 and fabricating fillers that alias old surfaces: those
         * fillers enter short_ref_ and poison the new sequence's
         * reference lists (TD-30). prev_poc_msb = 1<<16 makes the IDR
         * POC larger than any picture of the previous sequence, the
         * same shape FFmpeg's init_poc produces. */
        remove_all_refs();
        poc_.prev_frame_num = 0;
        poc_.prev_frame_num_offset = 0;
        poc_.prev_poc_msb = 1 << 16;
        poc_.prev_poc_lsb = -1;
        for (int& p : last_pocs_) p = kIntMin;
    }
    poc_.frame_num = first.frame_num;
    poc_.poc_lsb = first.poc_lsb;
    poc_.delta_poc_bottom = first.delta_poc_bottom;
    poc_.delta_poc[0] = first.delta_poc[0];
    poc_.delta_poc[1] = first.delta_poc[1];

    /* Gap shortening: don't fabricate more fillers than refs. */
    if (poc_.frame_num != poc_.prev_frame_num) {
        int unwrap = poc_.prev_frame_num;
        const int max_frame_num = 1 << sps.log2_max_frame_num;
        if (unwrap > poc_.frame_num) unwrap -= max_frame_num;
        if (poc_.frame_num - unwrap > sps.ref_frame_count) {
            unwrap = (poc_.frame_num - sps.ref_frame_count) - 1;
            if (unwrap < 0) unwrap += max_frame_num;
            poc_.prev_frame_num = unwrap;
        }
    }

    /* Missing frames (frame_num gaps): each becomes a short-ref entry
     * aliasing the previous reference's surface (FFmpeg hwaccel shares
     * the buffer through ff_thread_ref_frame). */
    while (poc_.frame_num != poc_.prev_frame_num &&
           poc_.frame_num !=
               (poc_.prev_frame_num + 1) % (1 << sps.log2_max_frame_num)) {
        H264DpbPic* prev = short_ref_count_ ? short_ref_[0] : nullptr;
        H264DpbPic* filler = alloc_pic(sps, poc_.prev_frame_num);
        if (!filler) return nullptr;
        filler->nonexisting = true;
        filler->invalid_gap = !sps.gaps_in_frame_num_allowed_flag;
        if (prev && !prev->nonexisting) {
            /* alias: borrow the previous surface (retain once more) */
            if (hooks_.retain) hooks_.retain(hooks_.user, prev->slot);
            if (filler->slot >= 0 && hooks_.release)
                hooks_.release(hooks_.user, filler->slot);
            filler->slot = prev->slot;
            filler->alias = true;
            filler->poc = prev->poc + 2;
        } else {
            filler->poc = 0; /* head-of-stream loss: undefined content */
        }
        poc_.prev_frame_num =
            (poc_.prev_frame_num + 1) & ((1 << sps.log2_max_frame_num) - 1);
        cur_ = filler;
        execute_ref_marking(sps, first, /*force_sliding=*/true);
        cur_ = nullptr;
    }

    H264DpbPic* pic = alloc_pic(sps, first.frame_num);
    if (!pic) return nullptr;
    cur_ = pic;
    pic->key = first.idr_flag;
    pic->is_b_type = first.is_b();
    if (!init_poc(sps, first, pic->field_poc)) {
        cur_ = nullptr;
        free_pic(pic);
        return nullptr;
    }
    pic->poc = pic->field_poc[0];
    pic->is_ref = false;

    /* Recovery: IDR recovers everything after it (FFmpeg
     * FRAME_RECOVERED_IDR); SEI recovery points are not parsed - mid
     * -GOP joins stay unrecovered until the next IDR (documented). */
    if (pic->key) frame_recovered_idr_ = true;
    pic->recovered = frame_recovered_idr_;

    release_unused(cur_); /* keep the picture just allocated */
    select_output_frame(sps);
    return pic;
}

bool H264Dpb::finish_frame(const H264Sps& sps, const H264SliceHeader& first,
                           bool decode_ok) {
    if (!cur_) return false;
    if (first.nal_ref_idc && decode_ok) {
        /* Marking errors are tolerated (FFmpeg non-EXPLODE shape) -
         * the bookkeeping ran for every op it accepted. */
        execute_ref_marking(sps, first);
        poc_.prev_poc_msb = poc_.poc_msb;
        poc_.prev_poc_lsb = poc_.poc_lsb;
    }
    poc_.prev_frame_num_offset = poc_.frame_num_offset;
    poc_.prev_frame_num = poc_.frame_num;
    cur_ = nullptr;
    return decode_ok;
}

/* ---- reference list construction (FFmpeg h264_refs.c) ------------- */

int H264Dpb::add_sorted(H264DpbPic** sorted, H264DpbPic** src, int len,
                        int limit, bool dir) {
    int out_i = 0;
    for (;;) {
        int best_poc = dir ? kIntMin : kIntMax;
        for (int i = 0; i < len; ++i) {
            const int poc = src[i]->poc;
            if (((poc > limit) ^ dir) && ((poc < best_poc) ^ dir)) {
                best_poc = poc;
                sorted[out_i] = src[i];
            }
        }
        if (best_poc == (dir ? kIntMin : kIntMax)) break;
        limit = sorted[out_i++]->poc - dir;
    }
    return out_i;
}

int H264Dpb::build_def_list(RefPtr* def, int def_len, H264DpbPic** in,
                            int len, bool is_long) {
    /* Frame pictures: one entry per reference (the field-parity second
     * pass of FFmpeg's loop cannot match - sel^3 == 0). The raw index
     * `i` supplies the long-term pic id, exactly like FFmpeg. */
    int index = 0;
    for (int i = 0; i < len; ++i) {
        if (!(in[i] && in[i]->is_ref)) continue;
        if (index >= def_len) return -1;
        in[i]->pic_id = is_long ? i : in[i]->frame_num;
        def[index].pic = in[i];
        def[index].poc = in[i]->poc;
        def[index].pic_id = in[i]->pic_id;
        def[index].structure = 3;
        ++index;
    }
    return index;
}

void H264Dpb::fill_va_pic(H264RefEntry* dst, const H264DpbPic* pic) {
    dst->slot = pic->slot;
    dst->flags = pic->va_flags();
    dst->frame_idx = pic->va_frame_idx();
    dst->top_poc = pic->field_poc[0] == kIntMax ? 0 : pic->field_poc[0];
    dst->bottom_poc = pic->field_poc[1] == kIntMax ? 0 : pic->field_poc[1];
}

bool H264Dpb::apply_rplm(const H264Sps& sps, const H264SliceHeader& sl,
                         RefPtr (*lists)[kMaxList], int list) {
    int pred = sl.frame_num;
    const int max_pic_num = 1 << sps.log2_max_frame_num;
    for (int index = 0; index < sl.nb_rplm[list]; ++index) {
        const int op = sl.rplm[list][index].op;
        const int val = sl.rplm[list][index].val;
        H264DpbPic* ref = nullptr;
        int i = 0;
        if (op == 0 || op == 1) {
            const int abs_diff = val + 1;
            if (abs_diff > max_pic_num) return false;
            pred += op == 0 ? -abs_diff : abs_diff;
            pred &= max_pic_num - 1;
            for (i = short_ref_count_ - 1; i >= 0; --i) {
                if (short_ref_[i]->frame_num == pred) {
                    ref = short_ref_[i];
                    break;
                }
            }
            if (ref) ref->pic_id = pred;
        } else { /* op == 2 */
            const int long_idx = val;
            if (long_idx > 31) return false;
            ref = long_idx < 16 ? long_ref_[long_idx] : nullptr;
            if (ref) {
                ref->pic_id = long_idx;
                i = 0;
            } else {
                i = -1;
            }
        }
        if (i < 0) {
            /* reference missing during reorder: entry zeroed, the
             * default fill below substitutes list[0] */
            lists[list][index] = RefPtr{};
            continue;
        }
        /* move the found entry to position index */
        int k;
        for (k = index; k + 1 < sl.ref_count[list]; ++k) {
            if (lists[list][k].pic &&
                lists[list][k].pic->long_ref == ref->long_ref &&
                lists[list][k].pic_id == ref->pic_id)
                break;
        }
        for (; k > index; --k) lists[list][k] = lists[list][k - 1];
        lists[list][index].pic = ref;
        lists[list][index].poc = ref->poc;
        lists[list][index].pic_id = ref->pic_id;
        lists[list][index].structure = 3;
    }
    return true;
}

bool H264Dpb::build_ref_lists(const H264Sps& sps, const H264SliceHeader& sl,
                              H264RefEntry out[2][kMaxList]) {
    /* zero everything, then zero-extend later (VA needs 32 entries) */
    for (int l = 0; l < 2; ++l)
        for (int k = 0; k < kMaxList; ++k) out[l][k] = H264RefEntry{};
    if (sl.list_count == 0) return true;

    /* Work lists (FFmpeg H264Ref form). */
    RefPtr ref_list[2][kMaxList];
    int lens[2] = {0, 0};
    const int cur_poc = cur_ ? cur_->poc : 0;

    if (sl.is_b()) {
        H264DpbPic* sorted[64];
        for (int list = 0; list < 2; ++list) {
            int len = add_sorted(sorted, short_ref_, short_ref_count_,
                                 cur_poc, (list == 0));
            len += add_sorted(sorted + len, short_ref_, short_ref_count_,
                              cur_poc, (list != 0));
            int n = build_def_list(ref_list[list], kMaxList, sorted, len,
                                   false);
            if (n < 0) return false;
            lens[list] = n;
            n = build_def_list(ref_list[list] + lens[list],
                               kMaxList - lens[list], long_ref_, 16, true);
            if (n < 0) return false;
            lens[list] += n;
            if (lens[list] < sl.ref_count[list])
                for (int k = lens[list]; k < sl.ref_count[list]; ++k)
                    ref_list[list][k] = RefPtr{};
        }
        /* FFmpeg's identical-list swap check (compares first buffers):
         * our slots serve the same role. */
        if (lens[0] == lens[1] && lens[1] > 1) {
            int k = 0;
            for (; k < lens[0] && ref_list[0][k].pic->slot ==
                                          ref_list[1][k].pic->slot;
                 ++k) {
            }
            if (k == lens[0]) std::swap(ref_list[1][0], ref_list[1][1]);
        }
    } else {
        int len = build_def_list(ref_list[0], kMaxList, short_ref_,
                                 short_ref_count_, false);
        if (len < 0) return false;
        len += build_def_list(ref_list[0] + len, kMaxList - len, long_ref_,
                              16, true);
        if (len < 0) return false;
        if (len < sl.ref_count[0])
            for (int k = len; k < sl.ref_count[0]; ++k)
                ref_list[0][k] = RefPtr{};
    }

    /* Reorder operations. */
    for (int list = 0; list < sl.list_count; ++list)
        if (!apply_rplm(sps, sl, ref_list, list)) return false;

    /* Default fill: any missing entry borrows list[list][0]. */
    for (int list = 0; list < sl.list_count; ++list) {
        const RefPtr default_ref = ref_list[list][0];
        for (int index = 0; index < sl.ref_count[list]; ++index) {
            if (ref_list[list][index].pic) {
                fill_va_pic(&out[list][index], ref_list[list][index].pic);
            } else {
                if (!default_ref.pic) return false; /* FFmpeg: error */
                fill_va_pic(&out[list][index], default_ref.pic);
            }
        }
    }
    return true;
}

} // namespace parse
} // namespace ucodec
