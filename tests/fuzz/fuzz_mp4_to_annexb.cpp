// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* libFuzzer target: Mp4ToAnnexb (the in-library avcC/hvcC -> Annex-B
 * converter). Input layout:
 *
 *   byte 0      extradata length selector (length = value % (size - 1))
 *   bytes 1..n  extradata blob (avcC/hvcC, or Annex-B pass-through)
 *   rest        one length-prefixed sample
 *
 * Both families run over the same split; the converter's init decides
 * whether the blob is structured extradata and the sample framing then
 * decides the conversion outcome. */
#include <cstddef>
#include <cstdint>
#include <vector>

#include "fuzz_util.h"
#include "parse/extradata.h"

using ucodec::parse::Mp4ToAnnexb;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2 || size > ucodec_fuzz::kMaxInput) return 0;

    const size_t xd_size = data[0] % (size - 1);
    const uint8_t* xd = data + 1;
    const uint8_t* sample = xd + xd_size;
    const int sample_size = static_cast<int>(size - 1 - xd_size);

    for (Mp4ToAnnexb::Family family :
         {Mp4ToAnnexb::Family::H264, Mp4ToAnnexb::Family::Hevc}) {
        Mp4ToAnnexb bsf;
        if (!bsf.init(family, xd, static_cast<int>(xd_size))) continue;
        std::vector<uint8_t> out;
        bsf.convert(sample, sample_size, &out);
        /* The h264 state machine carries across packets: feed the same
         * sample a second time after reset and once without. */
        bsf.reset();
        bsf.convert(sample, sample_size, &out);
        bsf.convert(sample, sample_size, &out);
    }
    return 0;
}
