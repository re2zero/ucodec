// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* libFuzzer target: the libde265 engine's create-time shape gate. The
 * input is an extradata blob: hvcC (22-byte header + arrays), Annex-B
 * parameter sets, or garbage. The harness runs the same walk the engine
 * runs at create and then reads every accepted SPS through the
 * support predicate. */
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "fuzz_util.h"
#include "parse/hevc_ps.h"
#include "sw/hevc_shape_gate.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size > ucodec_fuzz::kMaxInput) return 0;
    std::vector<uint8_t> xd(data, data + size);
    ucodec::parse::HevcParamSets ps;
    std::string why;
    if (!ucodec::hevc_extradata_supported(xd, &ps, &why)) return 0;
    for (int id = 0; id < ucodec::parse::kHevcMaxSpsCount; ++id) {
        const ucodec::parse::HevcSps* sps = ps.sps(id);
        if (sps) (void)ucodec::hevc_sps_supported(*sps, &why);
    }
    return 0;
}
