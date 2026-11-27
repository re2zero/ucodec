// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* libFuzzer target: HevcParamSets (VPS/SPS/PPS host parser). Same input
 * convention as the h264 target: Annex-B when start codes are present,
 * otherwise one raw NAL. */
#include <cstddef>
#include <cstdint>
#include <vector>

#include "fuzz_util.h"
#include "parse/bitreader.h"
#include "parse/hevc_ps.h"

using namespace ucodec::parse;

namespace {

int hevc_nal_type(const uint8_t* p, int size) {
    return size >= 1 ? (p[0] >> 1) & 0x3f : -1;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2 || size > ucodec_fuzz::kMaxInput) return 0;

    std::vector<RawNal> nals;
    if (!split_annexb(data, static_cast<int>(size), &nals)) {
        RawNal n{};
        n.data = data;
        n.size = static_cast<int>(size);
        nals.push_back(n);
    }

    HevcParamSets ps;
    std::vector<uint8_t> scratch;
    for (const RawNal& n : nals) {
        if (n.size < 2) continue;
        const int type = hevc_nal_type(n.data, n.size);
        if (type != HEVC_NAL_VPS && type != HEVC_NAL_SPS &&
            type != HEVC_NAL_PPS) {
            continue;
        }
        const ucodec_fuzz::RbspView rbsp =
            ucodec_fuzz::rbsp_view(n.data, n.size, &scratch);
        if (rbsp.size <= 2) continue;
        BitReader rb(rbsp.data + 2, rbsp.size - 2); /* 2-byte NAL header */
        if (type == HEVC_NAL_VPS) {
            ps.put_vps(&rb);
        } else if (type == HEVC_NAL_SPS) {
            ps.put_sps(&rb);
        } else {
            ps.put_pps(&rb);
        }
    }
    for (int id = 0; id < kHevcMaxSpsCount; ++id) {
        const HevcSps* sps = ps.sps(id);
        if (sps) (void)sps->ctb_width;
    }
    (void)ps.last_sps();
    return 0;
}
