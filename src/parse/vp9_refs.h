// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VP9 reference ring (E5c host layer): the eight refreshable slots
 * defined by the VP9 Bitstream & Decoding Process Specification v0.6,
 * section 7.2.6. refresh_frame_flags copies the current picture into
 * every masked slot and carries the other slots forward unchanged -
 * invisible frames (show_frame == 0) refresh the ring exactly the same
 * way. That asymmetry is the alt-ref mechanism: such a frame stays in
 * its slot and reaches the display only through a later
 * show_existing_frame.
 *
 * Slots own surfaces through hooks, like the H.264/HEVC DPBs, so the
 * refresh semantics unit-test without a GPU. */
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
     * exhausted (the caller reports a packet error, as with any
     * unavailable reference surface). */
    int alloc_current() {
        return hooks_.alloc ? hooks_.alloc(hooks_.user) : -1;
    }

    /* Reference-frame setup and the end-of-frame swap are collapsed:
     * decode is synchronous, so next_refs[i] = mask&(1<<i) ? current
     * : refs[i] commits directly. Runs on decode success only - a failed decode
     * returns before the commit block. */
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
