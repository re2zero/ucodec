// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* libFuzzer target: H264ParamSets (SPS/PPS host parser). Arbitrary
 * bytes are treated as Annex-B; when they carry no start code the whole
 * buffer is parsed as one NAL so the parser still sees structured
 * input. */
#include <cstddef>
#include <cstdint>
#include <vector>

#include "fuzz_util.h"
#include "parse/bitreader.h"
#include "parse/h264_ps.h"

using namespace ucodec::parse;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2 || size > ucodec_fuzz::kMaxInput) return 0;

    std::vector<RawNal> nals;
    if (!split_annexb(data, static_cast<int>(size), &nals)) {
        RawNal n{};
        n.data = data;
        n.size = static_cast<int>(size);
        n.type = data[0] & 0x1f;
        n.ref_idc = (data[0] >> 5) & 0x3;
        nals.push_back(n);
    }

    H264ParamSets ps;
    std::vector<uint8_t> scratch;
    for (const RawNal& n : nals) {
        if (n.size < 2) continue;
        const ucodec_fuzz::RbspView rbsp =
            ucodec_fuzz::rbsp_view(n.data, n.size, &scratch);
        if (rbsp.size <= 1) continue;
        BitReader rb(rbsp.data + 1, rbsp.size - 1); /* skip NAL header */
        if (n.type == 7) {
            ps.put_sps(&rb);
        } else if (n.type == 8) {
            ps.put_pps(&rb);
        }
    }
    /* Touch the accepted stores so the getters are on the fuzz path. */
    for (int id = 0; id < 32; ++id) {
        const H264Sps* sps = ps.sps(id);
        if (sps) (void)sps->width();
    }
    (void)ps.last_sps();
    return 0;
}
