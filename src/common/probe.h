// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Discovery layer (internal): render node enumeration, VAAPI init, and
 * one trial encode + trial decode per process (cached). Public surface
 * is ucodec_probe() in include/ucodec/ucodec.h.
 *
 * Test hooks (env, documented in docs/TESTING.md, not public API):
 *   UCODEC_RENDER_NODE   force a specific render node, or "none"
 *   UCODEC_FORCE_NO_HW=1 behave as if no GPU exists
 *   UCODEC_FORCE_HW_FAIL=1  simulate: node present, vaInitialize ok,
 *                        but every hw encode/decode attempt fails
 *                        (broken driver) - machine-independent
 */
#ifndef UCODEC_SRC_COMMON_PROBE_H
#define UCODEC_SRC_COMMON_PROBE_H

#include "ucodec/ucodec.h"

#include <mutex>
#include <string>

namespace ucodec {

struct ProbeDetail {
    ucodec_probe_result pub{};
    std::string reason;      /* human-readable decision trail */
    bool forced_no_hw = false;
    bool forced_hw_fail = false;
};

/* Thread-safe, computed once per process. */
const ProbeDetail& probe_cached();

/* FFmpeg-level trial on `render_node`: one 64x64 NV12 trial encode and
 * one embedded-stream trial decode per codec row of the codec table,
 * filling the vaapi_enc/vaapi_dec bits of pub->codec_caps. Cheap to
 * call directly (used by tests); sessions use probe_cached(). */
void run_hw_trials(const char* render_node, ucodec_probe_result* pub,
                   std::string* reason);

} // namespace ucodec

#endif
