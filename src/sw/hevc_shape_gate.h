// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* HEVC stream-shape gate, shared by the direct libde265 engine and the
 * P2-2 fuzz harness. The gate owns the "is this stream deliverable on
 * the public RAM face" decision: 4:2:0 at 8 or 10 bits, parsed from the
 * stream's own parameter sets (hvcC/Annex-B extradata at create, the
 * first VCL NAL for in-band parameter sets).
 *
 * Keeping it in its own translation unit (rather than as a static
 * helper inside de265_decoder.cpp) lets the fuzzer drive the exact code
 * the decoder runs, including the hvcC array walk. */
#ifndef UCODEC_SRC_SW_HEVC_SHAPE_GATE_H
#define UCODEC_SRC_SW_HEVC_SHAPE_GATE_H

#include <cstdint>
#include <string>
#include <vector>

#include "parse/hevc_ps.h"

namespace ucodec {

/* Parse one VPS/SPS/PPS NAL (with its 2-byte NAL header) into the store.
 * Returns false for non-parameter-set NALs and for rejected syntax; the
 * caller treats both as "nothing new to record". */
bool hevc_param_set_parse(parse::HevcParamSets* ps, const uint8_t* data,
                          int size);

/* The direct engine's public face is 4:2:0 8/10-bit (YUV420P /
 * YUV420P10). Everything else is undeliverable, not merely
 * undecodable - libde265 allocates the images, the callback contract
 * has no format to hand them out as. */
bool hevc_sps_supported(const parse::HevcSps& sps, std::string* why);

/* Create-time shape gate for length-prefixed sessions: walk hvcC (or an
 * Annex-B extradata blob) and refuse when every SPS it carries is
 * outside the contract. A blob that cannot be walked, or that carries
 * no SPS at all, stays "unknown" - the first VCL NAL then decides, so
 * create never claims knowledge it does not have. */
bool hevc_extradata_supported(const std::vector<uint8_t>& xd,
                              parse::HevcParamSets* ps, std::string* why);

} // namespace ucodec

#endif
