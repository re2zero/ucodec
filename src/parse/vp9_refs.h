// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2013 Ronald S. Bultje
// SPDX-FileCopyrightText: 2013 Clément Bœsch
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VP9 reference ring (E5c host layer): the 8 refreshable slots
 * (FFmpeg VP9SharedContext->refs[]) with the refresh-frame semantics
 * of vp9.c decode_frame_header: refreshrefmask copies the current
 * picture into the masked slots and carries every other slot forward,
 * unconditionally - invisible frames refresh exactly the same way
 * (that is the alt-ref mechanism: show_frame=0 frames stay in their
 * slots and reach the output only through a later show_existing_
 * frame). Slots own surfaces through hooks, like the h264/hevc DPBs,
 * so the semantics unit-test without a GPU. */
#ifndef UCODEC_SRC_PARSE_VP9_REFS_H
#define UCODEC_SRC_PARSE_VP9_REFS_H

#include <cstdint>

#include "vp9_frame.h"

namespace ucodec {
namespace parse {

struct Vp9RefHooks {
    int (*alloc)(void* user) = nullptr; /* -1 = pool exhausted */
    /* refcounted slots: one surface can sit in several slots at once
     * (a keyframe refreshes all 8 with the same picture), so refresh
     * retains per slot and releases the replaced holder */
    void (*retain)(void* user, int surface) = nullptr;
    void (*release)(void* user, int surface) = nullptr;
    void* user = nullptr;
};

struct Vp9RefSlot {
    int surface = -1; /* hook-owned pool slot; -1 = none */
    bool valid = false;
    bool key = false;
    int width = 0;
    int height = 0;
};

class Vp9RefRing {
public:
    void reset(const Vp9RefHooks& hooks) { hooks_ = hooks; }

    /* Parser view of the current slot state. */
    Vp9RefView view() const {
        return Vp9RefView{dims_, valid_};
    }

    const Vp9RefSlot& slot(int i) const { return slots_[i & 7]; }

    /* Allocate the current picture's surface; -1 when the pool is
     * exhausted (the caller reports a packet error, like FFmpeg's
     * get_buffer failure). */
    int alloc_current() {
        return hooks_.alloc ? hooks_.alloc(hooks_.user) : -1;
    }

    /* FFmpeg's ref frame setup + the end-of-frame swap collapsed: the
     * decode is synchronous, so next_refs[i] = mask&(1<<i) ? current
     * : refs[i] commits directly. Runs on decode success only - the
     * FFmpeg hwaccel error path returns before the finish block. */
    void refresh(uint8_t mask, int surface, int w, int h, bool key) {
        for (int i = 0; i < 8; ++i) {
            if (!(mask & (1 << i))) continue;
            if (slots_[i].surface >= 0 && hooks_.release)
                hooks_.release(hooks_.user, slots_[i].surface);
            if (hooks_.retain) hooks_.retain(hooks_.user, surface);
            slots_[i].surface = surface;
            slots_[i].valid = true;
            slots_[i].key = key;
            slots_[i].width = w;
            slots_[i].height = h;
            valid_[i] = true;
            dims_[i][0] = w;
            dims_[i][1] = h;
        }
    }

    /* Session rebuild / flush: drop every slot (surfaces are being
     * torn down by the caller). */
    void release_all() {
        for (Vp9RefSlot& s : slots_) {
            if (s.surface >= 0 && hooks_.release)
                hooks_.release(hooks_.user, s.surface);
            s = Vp9RefSlot{};
        }
        for (int i = 0; i < 8; ++i) {
            valid_[i] = false;
            dims_[i][0] = dims_[i][1] = 0;
        }
    }

    bool any_valid() const {
        for (const bool v : valid_)
            if (v) return true;
        return false;
    }

private:
    Vp9RefHooks hooks_;
    Vp9RefSlot slots_[8];
    bool valid_[8] = {};
    int dims_[8][2] = {};
};

} // namespace parse
} // namespace ucodec

#endif
