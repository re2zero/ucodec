// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* H.264 DPB, POC and reference list logic from ITU-T Rec. H.264.
 * See h264_dpb.h for the clause map and the missing-frame policy. */
#include "h264_dpb.h"

#include <algorithm>

namespace ucodec {
namespace parse {

namespace {
constexpr int kNoPoc = 0x7fffffff;
constexpr int kMinPoc = -0x7fffffff;
} // namespace

void H264Dpb::reset(const H264Sps& sps, const H264DpbHooks& hooks) {
    destroy();
    hooks_ = hooks;
    poc_ = PocState{};
    for (int& poc : last_pocs_) poc = kMinPoc;
    next_outputed_poc_ = kMinPoc;
    has_b_frames_ = 0;
    bitstream_restriction_ = sps.bitstream_restriction_flag != 0;
    if (bitstream_restriction_)
        has_b_frames_ = std::max(has_b_frames_, sps.num_reorder_frames);
    frame_recovered_idr_ = false;
    mmco_reset_seen_ = false;
    cur_ = nullptr;
}

void H264Dpb::destroy() {
    for (H264DpbPic& pic : dpb_) {
        if (pic.slot >= 0 && hooks_.release)
            hooks_.release(hooks_.user, pic.slot);
        pic = H264DpbPic{};
    }
    short_ref_count_ = 0;
    long_ref_count_ = 0;
    delayed_count_ = 0;
    ready_.clear();
    cur_ = nullptr;
}

H264DpbPic* H264Dpb::allocate_picture(int frame_num) {
    H264DpbPic* pic = nullptr;
    for (H264DpbPic& candidate : dpb_) {
        if (candidate.slot < 0 && !candidate.in_queue &&
            !candidate.is_ref && !candidate.emitted) {
            pic = &candidate;
            break;
        }
    }
    if (!pic) return nullptr;
    *pic = H264DpbPic{};
    pic->frame_num = frame_num;
    pic->field_poc[0] = pic->field_poc[1] = kNoPoc;
    pic->slot = hooks_.alloc ? hooks_.alloc(hooks_.user) : -1;
    if (pic->slot < 0) return nullptr;
    return pic;
}

/* A picture that left the reference lists and the output queue gives
 * its surface back. */
void H264Dpb::release_picture(H264DpbPic* pic) {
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

void H264Dpb::release_orphan_slots(H264DpbPic* keep) {
    for (H264DpbPic& pic : dpb_) {
        if (&pic == keep) continue;
        if (pic.slot < 0) continue;
        if (!pic.is_ref && !pic.in_queue && !pic.held) release_picture(&pic);
    }
}

H264DpbPic* H264Dpb::find_short_ref(int frame_num, int* index) {
    for (int i = 0; i < short_ref_count_; ++i) {
        if (short_ref_[i]->frame_num == frame_num) {
            *index = i;
            return short_ref_[i];
        }
    }
    return nullptr;
}

void H264Dpb::erase_short_ref(int index) {
    short_ref_[index] = nullptr;
    if (--short_ref_count_ > 0 && index < short_ref_count_) {
        std::memmove(&short_ref_[index], &short_ref_[index + 1],
                     sizeof(H264DpbPic*) *
                         static_cast<size_t>(short_ref_count_ - index));
    }
}

H264DpbPic* H264Dpb::drop_short_ref(int frame_num, uint32_t refmask) {
    int index = 0;
    H264DpbPic* pic = find_short_ref(frame_num, &index);
    if (!pic) return nullptr;
    /* Frame pictures are marked as a whole (8.2.5.1). */
    pic->is_ref = pic->is_ref && refmask != 0;
    if (!pic->is_ref) erase_short_ref(index);
    return pic;
}

H264DpbPic* H264Dpb::drop_long_ref(int index, uint32_t refmask) {
    H264DpbPic* pic = long_ref_[index];
    if (!pic) return nullptr;
    pic->is_ref = pic->is_ref && refmask != 0;
    if (!pic->is_ref) {
        pic->long_ref = false;
        long_ref_[index] = nullptr;
        --long_ref_count_;
    }
    return pic;
}

void H264Dpb::clear_all_refs() {
    while (short_ref_count_) drop_short_ref(short_ref_[0]->frame_num, 0);
    for (int i = 0; i < 16; ++i)
        if (long_ref_[i]) drop_long_ref(i, 0);
    long_ref_count_ = 0;
}

/* 8.2.5.3 sliding window: when the DPB is full, the oldest short-term
 * reference (largest frame_num distance) leaves. */
void H264Dpb::sliding_window_marking(const H264Sps& sps) {
    if (short_ref_count_ &&
        long_ref_count_ + short_ref_count_ >= sps.ref_frame_count) {
        drop_short_ref(short_ref_[short_ref_count_ - 1]->frame_num, 0);
    }
}

/* 8.2.5.1/8.2.5.4: assign the reference marking of the finished
 * picture and apply its MMCO commands. */
bool H264Dpb::apply_marking(const H264Sps& sps,
                            const H264SliceHeader& first,
                            bool force_sliding) {
    bool current_ref_assigned = false;
    bool error = false;
    /* An IDR forces the sliding-window path for its gap fillers; an
     * explicit MMCO list is otherwise the marking mode. */
    const bool use_mmco = !force_sliding && first.explicit_ref_marking;

    if (first.idr_flag && !force_sliding && first.idr_long_term) {
        /* IDR with long_term_reference_flag: the picture becomes
         * long-term reference 0. */
        if (short_ref_count_ && short_ref_[0] == cur_)
            erase_short_ref(0);
        if (long_ref_[0] && long_ref_[0] != cur_) drop_long_ref(0, 0);
        if (long_ref_[0] != cur_) {
            long_ref_[0] = cur_;
            cur_->long_ref = true;
            cur_->pic_id = 0;
            ++long_ref_count_;
        }
        cur_->is_ref = true;
        current_ref_assigned = true;
    } else if (!use_mmco) {
        sliding_window_marking(sps);
    } else {
        for (int i = 0; i < first.nb_mmco; ++i) {
            const H264SliceHeader::Mmco& command = first.mmco[i];
            H264DpbPic* pic = nullptr;
            int index = 0;
            if (command.op == H264_MMCO_SHORT2UNUSED ||
                command.op == H264_MMCO_SHORT2LONG) {
                pic = find_short_ref(command.short_pic_num, &index);
                if (!pic) {
                    /* The short-term picture must exist, unless the
                     * MMCO3 target is already the long-term picture
                     * with the same frame_num (8.2.5.4). */
                    if (command.op != H264_MMCO_SHORT2LONG ||
                        !long_ref_[command.long_arg] ||
                        long_ref_[command.long_arg]->frame_num !=
                            command.short_pic_num)
                        error = true;
                    continue;
                }
            }
            switch (command.op) {
            case H264_MMCO_SHORT2UNUSED:
                drop_short_ref(command.short_pic_num, 0);
                break;
            case H264_MMCO_SHORT2LONG:
                if (long_ref_[command.long_arg] != pic)
                    drop_long_ref(command.long_arg, 0);
                erase_short_ref(index);
                long_ref_[command.long_arg] = pic;
                if (pic) {
                    pic->long_ref = true;
                    ++long_ref_count_;
                }
                break;
            case H264_MMCO_LONG2UNUSED:
                drop_long_ref(command.long_arg, 0);
                break;
            case H264_MMCO_LONG:
                /* The current picture becomes long-term at the given
                 * index (8.2.5.4). */
                if (short_ref_count_ && short_ref_[0] == cur_)
                    erase_short_ref(0);
                if (cur_->long_ref) {
                    for (index = 0; index < 16; ++index)
                        if (long_ref_[index] == cur_)
                            drop_long_ref(index, 0);
                }
                if (long_ref_[command.long_arg] != cur_) {
                    if (long_ref_[command.long_arg])
                        drop_long_ref(command.long_arg, 0);
                    long_ref_[command.long_arg] = cur_;
                    cur_->long_ref = true;
                    ++long_ref_count_;
                }
                cur_->is_ref = true;
                current_ref_assigned = true;
                break;
            case H264_MMCO_SET_MAX_LONG:
                for (index = command.long_arg; index < 16; ++index)
                    if (long_ref_[index]) drop_long_ref(index, 0);
                break;
            case H264_MMCO_RESET:
                /* memory_management_control_operation 5 starts a new
                 * coded video sequence at the current picture. */
                clear_all_refs();
                poc_.frame_num = 0;
                cur_->frame_num = 0;
                mmco_reset_seen_ = true;
                cur_->mmco_reset_flag = true;
                for (int& poc : last_pocs_) poc = kMinPoc;
                break;
            default:
                error = true;
                break;
            }
        }
    }

    if (!current_ref_assigned) {
        /* Insert the current picture as the newest short-term
         * reference. Gap fillers take this path too (they are marked
         * as short-term references by 8.2.5.3). */
        if (short_ref_count_) {
            std::memmove(&short_ref_[1], &short_ref_[0],
                         sizeof(H264DpbPic*) *
                             static_cast<size_t>(short_ref_count_));
        }
        short_ref_[0] = cur_;
        ++short_ref_count_;
        cur_->is_ref = true;
    }

    if (long_ref_count_ + short_ref_count_ >
        std::max(sps.ref_frame_count, 1)) {
        /* Too many references (corrupt stream): drop one. */
        error = true;
        if (long_ref_count_ && !short_ref_count_) {
            for (int i = 0; i < 16; ++i) {
                if (long_ref_[i]) {
                    drop_long_ref(i, 0);
                    break;
                }
            }
        } else if (short_ref_count_) {
            drop_short_ref(short_ref_[short_ref_count_ - 1]->frame_num, 0);
        }
    }

    /* Non-existing pictures that would fall outside the sliding
     * window expire (8.2.5.3). */
    for (int i = 0; i < short_ref_count_; ++i) {
        H264DpbPic* pic = short_ref_[i];
        if (!pic->invalid_gap) continue;
        const int max_frame_num = 1 << sps.log2_max_frame_num;
        const int distance =
            (cur_->frame_num - pic->frame_num) & (max_frame_num - 1);
        if (distance > sps.ref_frame_count) {
            drop_short_ref(pic->frame_num, 0);
            --i;
        }
    }
    return !error;
}

/* 8.2.1: picture order count derivation for frame pictures. */
bool H264Dpb::compute_poc(const H264Sps& sps,
                          const H264SliceHeader& first, int* field_poc) {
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
        field_poc[1] += poc_.delta_poc_bottom;
    } else if (sps.poc_type == 1) {
        int abs_frame_num = 0;
        if (sps.poc_cycle_length != 0)
            abs_frame_num = poc_.frame_num_offset + poc_.frame_num;
        if (!first.nal_ref_idc && abs_frame_num > 0) --abs_frame_num;

        int expected_delta_per_cycle = 0;
        for (int i = 0; i < sps.poc_cycle_length; ++i)
            expected_delta_per_cycle += sps.offset_for_ref_frame[i];

        int expected_poc = 0;
        if (abs_frame_num > 0) {
            const int cycle = (abs_frame_num - 1) / sps.poc_cycle_length;
            const int in_cycle = (abs_frame_num - 1) % sps.poc_cycle_length;
            expected_poc = cycle * expected_delta_per_cycle;
            for (int i = 0; i <= in_cycle; ++i)
                expected_poc += sps.offset_for_ref_frame[i];
        }
        if (!first.nal_ref_idc)
            expected_poc += sps.offset_for_non_ref_pic;

        field_poc[0] = expected_poc + poc_.delta_poc[0];
        field_poc[1] =
            field_poc[0] + sps.offset_for_top_to_bottom_field +
            poc_.delta_poc[1];
    } else { /* pic_order_cnt_type == 2 */
        int poc = 2 * (poc_.frame_num_offset + poc_.frame_num);
        if (!first.nal_ref_idc) --poc;
        field_poc[0] = field_poc[1] = poc;
    }
    return field_poc[0] != kNoPoc && field_poc[1] != kNoPoc;
}

/* C.4.4/C.4.5: decide whether a queued picture is emitted now. The
 * reorder depth is estimated from the POC sequence (an IDR or MMCO5
 * restarts it); `has_b_frames_` is the allowed queue depth. */
void H264Dpb::queue_output(const H264Sps& sps) {
    H264DpbPic* cur = cur_;
    if (!cur) return;
    cur->mmco_reset_flag = cur->mmco_reset_flag || mmco_reset_seen_;
    mmco_reset_seen_ = false;

    if (sps.bitstream_restriction_flag)
        has_b_frames_ = std::max(has_b_frames_, sps.num_reorder_frames);

    /* Keep the last decoded POCs sorted; the insertion point estimates
     * how far this picture is out of display order. */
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
        (last_pocs_[14] > kMinPoc && last_pocs_[15] - last_pocs_[14] > 2))
        out_of_order = std::max(out_of_order, 1);
    if (out_of_order == 16) {
        /* POC jumped backwards beyond the window: restart the
         * sequence estimate. */
        for (i = 1; i < 16; ++i) last_pocs_[i] = kMinPoc;
        last_pocs_[0] = cur->poc;
        cur->mmco_reset_flag = true;
    } else if (has_b_frames_ < out_of_order &&
               !sps.bitstream_restriction_flag) {
        has_b_frames_ = out_of_order;
    }

    if (delayed_count_ >= kMaxDelayed) {
        /* Safety valve (cannot fire under a legal delay window): emit
         * the oldest queued picture so the stream keeps flowing. */
        delayed_[0]->in_queue = false;
        delayed_[0]->emitted = true;
        ready_.push_back(delayed_[0]);
        for (i = 0; i + 1 < delayed_count_; ++i)
            delayed_[i] = delayed_[i + 1];
        --delayed_count_;
    }
    delayed_[delayed_count_++] = cur;
    cur->in_queue = true;
    const int queued = delayed_count_;

    /* Pick the smallest POC among the leading display-order group
     * (stop at an IDR / MMCO5 anchor - those restart display order). */
    H264DpbPic* out = delayed_[0];
    int out_index = 0;
    for (i = 1; i < queued && !delayed_[i]->key &&
                !delayed_[i]->mmco_reset_flag;
         ++i) {
        if (delayed_[i]->poc < out->poc) {
            out = delayed_[i];
            out_index = i;
        }
    }

    /* An IDR or an MMCO5 reset anchors a new display sequence: POC
     * restarts at 0 for it, so the previous sequence's last output
     * POC says nothing about it. This re-anchor is what keeps a
     * cross-parameter-set join (a fresh IDR is the only queued
     * picture after the old segment's delay drained) from dropping
     * the IDR and every following picture - the TD-29 fix, measured
     * on a two-segment recording join (20 of 20 delivered). */
    if ((cur->key || cur->mmco_reset_flag) && has_b_frames_ == 0) {
        next_outputed_poc_ = kMinPoc;
    } else if ((cur->key || cur->mmco_reset_flag) &&
               cur->poc < next_outputed_poc_) {
        next_outputed_poc_ = kMinPoc;
    }

    const bool out_of_order_output = out->poc < next_outputed_poc_;
    if (out_of_order_output || queued > has_b_frames_) {
        for (i = out_index; i + 1 < delayed_count_; ++i)
            delayed_[i] = delayed_[i + 1];
        --delayed_count_;
        out->in_queue = false;
    }
    if (!out_of_order_output && queued > has_b_frames_) {
        if (out_index == 0 && delayed_count_ > 0 &&
            (delayed_[0]->key || delayed_[0]->mmco_reset_flag)) {
            next_outputed_poc_ = kMinPoc;
        } else {
            next_outputed_poc_ = out->poc;
        }
        out->recovered = out->recovered || frame_recovered_idr_;
        out->emitted = true;
        if (out->recovered) {
            out->held = true;
            ready_.push_back(out);
        }
        /* Unrecovered pictures leave the queue without being
         * delivered (the chain has not seen a recovery point). */
    }
}

H264DpbPic* H264Dpb::pop_output() {
    if (ready_.empty()) return nullptr;
    H264DpbPic* pic = ready_.front();
    ready_.erase(ready_.begin());
    /* The caller delivers synchronously inside the decode call; after
     * this point the entry may recycle. */
    pic->held = false;
    return pic;
}

void H264Dpb::drain() {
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
        /* An IDR starts a new coded video sequence: references from the
         * previous sequence leave, and the frame_num/POC continuity
         * state restarts. Without the restart the gap logic would see
         * the previous sequence's last frame_num against the IDR's 0
         * and fabricate fillers that alias old surfaces (TD-30). The
         * large prev_poc_msb makes the IDR POC land after any picture
         * of the previous sequence. */
        clear_all_refs();
        poc_.prev_frame_num = 0;
        poc_.prev_frame_num_offset = 0;
        poc_.prev_poc_msb = 1 << 16;
        poc_.prev_poc_lsb = -1;
        for (int& poc : last_pocs_) poc = kMinPoc;
    }
    poc_.frame_num = first.frame_num;
    poc_.poc_lsb = first.poc_lsb;
    poc_.delta_poc_bottom = first.delta_poc_bottom;
    poc_.delta_poc[0] = first.delta_poc[0];
    poc_.delta_poc[1] = first.delta_poc[1];

    /* Limit the gap length: no more fillers than references. */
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

    /* Non-existing pictures for every missing frame_num. Each one
     * borrows the previous reference's surface (retained once more). */
    while (poc_.frame_num != poc_.prev_frame_num &&
           poc_.frame_num !=
               (poc_.prev_frame_num + 1) % (1 << sps.log2_max_frame_num)) {
        H264DpbPic* previous = short_ref_count_ ? short_ref_[0] : nullptr;
        H264DpbPic* filler = allocate_picture(poc_.prev_frame_num);
        if (!filler) return nullptr;
        filler->nonexisting = true;
        filler->invalid_gap = !sps.gaps_in_frame_num_allowed_flag;
        if (previous && !previous->nonexisting) {
            if (hooks_.retain) hooks_.retain(hooks_.user, previous->slot);
            if (filler->slot >= 0 && hooks_.release)
                hooks_.release(hooks_.user, filler->slot);
            filler->slot = previous->slot;
            filler->alias = true;
            filler->poc = previous->poc + 2;
        } else {
            filler->poc = 0; /* head-of-stream loss: undefined content */
        }
        poc_.prev_frame_num =
            (poc_.prev_frame_num + 1) & ((1 << sps.log2_max_frame_num) - 1);
        cur_ = filler;
        apply_marking(sps, first, /*force_sliding=*/true);
        cur_ = nullptr;
    }

    H264DpbPic* pic = allocate_picture(first.frame_num);
    if (!pic) return nullptr;
    cur_ = pic;
    pic->key = first.idr_flag;
    pic->is_b_type = first.is_b();
    if (!compute_poc(sps, first, pic->field_poc)) {
        cur_ = nullptr;
        release_picture(pic);
        return nullptr;
    }
    pic->poc = pic->field_poc[0];
    pic->is_ref = false;

    /* An IDR is a recovery point. SEI recovery points are not parsed:
     * mid-GOP joins stay unrecovered until the next IDR (documented). */
    if (pic->key) frame_recovered_idr_ = true;
    pic->recovered = frame_recovered_idr_;

    release_orphan_slots(cur_);
    queue_output(sps);
    return pic;
}

bool H264Dpb::finish_frame(const H264Sps& sps,
                           const H264SliceHeader& first, bool decode_ok) {
    if (!cur_) return false;
    if (first.nal_ref_idc && decode_ok) {
        /* Marking errors are tolerated: every command that could be
         * applied has been, and the stream keeps flowing. */
        apply_marking(sps, first);
        poc_.prev_poc_msb = poc_.poc_msb;
        poc_.prev_poc_lsb = poc_.poc_lsb;
    }
    poc_.prev_frame_num_offset = poc_.frame_num_offset;
    poc_.prev_frame_num = poc_.frame_num;
    cur_ = nullptr;
    return decode_ok;
}

/* ---- 8.2.4 reference list construction --------------------------- */

/* Collect references of one parity in POC order (the two passes of
 * 8.2.4.2.3: closest past, then closest future). */
int H264Dpb::append_poc_sorted(H264DpbPic** sorted, H264DpbPic** source,
                               int len, int limit, bool reverse) {
    int out = 0;
    for (;;) {
        int best = reverse ? kMinPoc : kNoPoc;
        for (int i = 0; i < len; ++i) {
            const int poc = source[i]->poc;
            if (((poc > limit) ^ reverse) && ((poc < best) ^ reverse)) {
                best = poc;
                sorted[out] = source[i];
            }
        }
        if (best == (reverse ? kMinPoc : kNoPoc)) break;
        limit = sorted[out++]->poc - (reverse ? 1 : 0);
    }
    return out;
}

/* 8.2.4.2.3: short-term (in POC order) then long-term references. */
int H264Dpb::build_initial_list(RefPtr* list, int list_len,
                                H264DpbPic** input, int input_len,
                                bool is_long) {
    int index = 0;
    for (int i = 0; i < input_len; ++i) {
        if (!(input[i] && input[i]->is_ref)) continue;
        if (index >= list_len) return -1;
        input[i]->pic_id = is_long ? i : input[i]->frame_num;
        list[index].pic = input[i];
        list[index].poc = input[i]->poc;
        list[index].pic_id = input[i]->pic_id;
        list[index].structure = 3;
        ++index;
    }
    return index;
}

void H264Dpb::fill_ref_entry(H264RefEntry* dst, const H264DpbPic* pic) {
    dst->slot = pic->slot;
    dst->flags = pic->va_flags();
    dst->frame_idx = pic->va_frame_idx();
    dst->top_poc = pic->field_poc[0] == kNoPoc ? 0 : pic->field_poc[0];
    dst->bottom_poc = pic->field_poc[1] == kNoPoc ? 0 : pic->field_poc[1];
}

/* 8.2.4.3: reorder the initial list according to the slice's
 * modification commands. */
bool H264Dpb::apply_list_modification(const H264Sps& sps,
                                      const H264SliceHeader& sl,
                                      RefPtr (*lists)[kMaxList], int list) {
    int predicted_pic_num = sl.frame_num;
    const int max_pic_num = 1 << sps.log2_max_frame_num;
    for (int index = 0; index < sl.nb_rplm[list]; ++index) {
        const int op = sl.rplm[list][index].op;
        const int value = sl.rplm[list][index].val;
        H264DpbPic* ref = nullptr;
        int found = 0;
        if (op == 0 || op == 1) { /* subtract / add a picture number */
            const int difference = value + 1;
            if (difference > max_pic_num) return false;
            predicted_pic_num += op == 0 ? -difference : difference;
            predicted_pic_num &= max_pic_num - 1;
            for (found = short_ref_count_ - 1; found >= 0; --found) {
                if (short_ref_[found]->frame_num == predicted_pic_num) {
                    ref = short_ref_[found];
                    break;
                }
            }
            if (ref) ref->pic_id = predicted_pic_num;
        } else { /* long-term reference index */
            const int long_index = value;
            if (long_index > 31) return false;
            ref = long_index < 16 ? long_ref_[long_index] : nullptr;
            if (ref) {
                ref->pic_id = long_index;
                found = 0;
            } else {
                found = -1;
            }
        }
        if (found < 0) {
            /* The reference is missing: the entry stays empty and the
             * default fill substitutes list[0]. */
            lists[list][index] = RefPtr{};
            continue;
        }
        /* Move the referenced picture to the requested position. */
        int position;
        for (position = index; position + 1 < sl.ref_count[list];
             ++position) {
            if (lists[list][position].pic &&
                lists[list][position].pic->long_ref == ref->long_ref &&
                lists[list][position].pic_id == ref->pic_id)
                break;
        }
        for (; position > index; --position)
            lists[list][position] = lists[list][position - 1];
        lists[list][index].pic = ref;
        lists[list][index].poc = ref->poc;
        lists[list][index].pic_id = ref->pic_id;
        lists[list][index].structure = 3;
    }
    return true;
}

bool H264Dpb::build_ref_lists(const H264Sps& sps,
                              const H264SliceHeader& sl,
                              H264RefEntry out[2][kMaxList]) {
    for (int list = 0; list < 2; ++list)
        for (int i = 0; i < kMaxList; ++i) out[list][i] = H264RefEntry{};
    if (sl.list_count == 0) return true;

    RefPtr working[2][kMaxList];
    int lengths[2] = {0, 0};
    const int current_poc = cur_ ? cur_->poc : 0;

    if (sl.is_b()) {
        /* 8.2.4.2.3: L0 = past-then-future, L1 = future-then-past. */
        H264DpbPic* sorted[64];
        for (int list = 0; list < 2; ++list) {
            int len = append_poc_sorted(sorted, short_ref_, short_ref_count_,
                                        current_poc, list == 0);
            len += append_poc_sorted(sorted + len, short_ref_,
                                     short_ref_count_, current_poc,
                                     list != 0);
            int count = build_initial_list(working[list], kMaxList, sorted,
                                           len, false);
            if (count < 0) return false;
            lengths[list] = count;
            count = build_initial_list(working[list] + lengths[list],
                                       kMaxList - lengths[list], long_ref_,
                                       16, true);
            if (count < 0) return false;
            lengths[list] += count;
            if (lengths[list] < sl.ref_count[list]) {
                for (int i = lengths[list]; i < sl.ref_count[list]; ++i)
                    working[list][i] = RefPtr{};
            }
        }
        /* Identical lists: swap the first two entries of L1 (the
         * 8.2.4.2.3 note for B slices with matching reference sets). */
        if (lengths[0] == lengths[1] && lengths[1] > 1) {
            int i = 0;
            for (; i < lengths[0] &&
                   working[0][i].pic->slot == working[1][i].pic->slot;
                 ++i) {
            }
            if (i == lengths[0]) std::swap(working[1][0], working[1][1]);
        }
    } else {
        int count = build_initial_list(working[0], kMaxList, short_ref_,
                                       short_ref_count_, false);
        if (count < 0) return false;
        count += build_initial_list(working[0] + count, kMaxList - count,
                                    long_ref_, 16, true);
        if (count < 0) return false;
        if (count < sl.ref_count[0]) {
            for (int i = count; i < sl.ref_count[0]; ++i)
                working[0][i] = RefPtr{};
        }
    }

    for (int list = 0; list < sl.list_count; ++list)
        if (!apply_list_modification(sps, sl, working, list)) return false;

    for (int list = 0; list < sl.list_count; ++list) {
        const RefPtr default_ref = working[list][0];
        for (int index = 0; index < sl.ref_count[list]; ++index) {
            if (working[list][index].pic) {
                fill_ref_entry(&out[list][index], working[list][index].pic);
            } else {
                if (!default_ref.pic) return false;
                fill_ref_entry(&out[list][index], default_ref.pic);
            }
        }
    }
    return true;
}

} // namespace parse
} // namespace ucodec
