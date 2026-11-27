// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* libFuzzer target: VP9 frame framing + uncompressed header. A packet
 * may be a superframe; the state persists across the frames of one
 * input, and the reference slots follow each accepted frame so inter
 * headers reach the reference-geometry checks. */
#include <cstddef>
#include <cstdint>
#include <vector>

#include "fuzz_util.h"
#include "parse/bitreader.h"
#include "parse/vp9_frame.h"

using namespace ucodec::parse;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2 || size > ucodec_fuzz::kMaxInput) return 0;

    int dims[8][2] = {};
    bool valid[8] = {};
    Vp9RefView refs{};
    refs.dims = dims;
    refs.valid = valid;

    Vp9HeaderState st{};
    std::vector<Vp9Subframe> frames;
    const int n = split_vp9_frames(data, static_cast<int>(size), &frames);
    for (int i = 0; i < n && i < 16; ++i) {
        const Vp9Subframe& sf = frames[static_cast<size_t>(i)];
        if (sf.size <= 0 || sf.offset < 0 ||
            sf.offset + sf.size > static_cast<int>(size)) {
            continue;
        }
        BitReader rb(data + sf.offset, sf.size);
        if (parse_uncompressed_header(&st, &rb, refs) != Vp9ParseResult::Ok)
            continue;
        derive_vp9_seg_params(&st);
        if (st.width <= 0 || st.height <= 0 ||
            st.width > (1 << 14) || st.height > (1 << 14)) {
            continue;
        }
        /* Accepted frame: refresh whatever slots the header asked for
         * (key/intra frames refresh all by construction in the parser's
         * contract; mirroring that is enough for the geometry checks). */
        for (int s = 0; s < 8; ++s) {
            dims[s][0] = st.width;
            dims[s][1] = st.height;
            valid[s] = true;
        }
    }
    return 0;
}
