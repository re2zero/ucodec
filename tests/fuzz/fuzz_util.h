// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Shared helpers for the P2-2 libFuzzer targets. The harnesses never
 * assert on parse outcomes - a rejected header is a valid result. They
 * only guarantee that arbitrary bytes cannot make the parsers read or
 * write out of bounds (ASan) and cannot hang (the 1 MiB cap keeps one
 * input small enough for the short CI smoke budget). */
#ifndef UCODEC_TESTS_FUZZ_UTIL_H
#define UCODEC_TESTS_FUZZ_UTIL_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "parse/bitreader.h"

namespace ucodec_fuzz {

constexpr size_t kMaxInput = 1u << 20; /* 1 MiB per input */

/* An RBSP view: `data` points either into the input (no EP bytes) or at
 * the scratch copy, so callers must keep both fields together. */
struct RbspView {
    const uint8_t* data = nullptr;
    int size = 0;
};

/* RBSP view of one NAL (header included), mirroring the engine callers:
 * unescape_rbsp may alias the input, so the size comes from the copy
 * when it was materialized. */
inline RbspView rbsp_view(const uint8_t* nal, int size,
                          std::vector<uint8_t>* scratch) {
    const uint8_t* p = ucodec::parse::unescape_rbsp(nal, size, scratch);
    return {p, p == scratch->data() ? static_cast<int>(scratch->size())
                                    : size};
}

} // namespace ucodec_fuzz

#endif
