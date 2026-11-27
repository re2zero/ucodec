// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Discovery layer (internal): render node enumeration, VAAPI init, and
 * one trial encode + trial decode per process (cached). Public surface
 * is ucodec_probe() / ucodec_probe_nodes() in include/ucodec/ucodec.h.
 *
 * P1-10: every enumerated node keeps its own per-codec trial bits, so a
 * session can pin a node (ucodec_*_config.render_node) or let the
 * automatic rule pick the first node that verified the requested shape.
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
#include <vector>

namespace ucodec {

/* One enumerated render node with its own trial results (P1-10).
 * `caps` is nulled out until vaInitialize succeeds; rows follow the
 * codec table order and carry the VAAPI bits only (NVENC/NVDEC address
 * the CUDA device, not a DRM node). */
struct NodeCaps {
    std::string node;
    std::string driver;
    bool vaapi = false;
    std::vector<ucodec_codec_caps> caps;
};

struct ProbeDetail {
    ucodec_probe_result pub{};
    std::string reason;      /* human-readable decision trail */
    bool forced_no_hw = false;
    bool forced_hw_fail = false;
    /* Every node the probe enumerated, in path order (P1-10). Empty for
     * the forced-no-hw / forced-hw-fail simulations. */
    std::vector<NodeCaps> nodes;
    /* Per-session view only (probe_for_session): the explicit render
     * node cannot serve this session's shape. VA gates refuse with
     * session_node_reason, which names the node; the rest of the chain
     * keeps running per allow_sw_fallback. */
    bool session_node_rejected = false;
    std::string session_node_reason;
};

/* Thread-safe, computed once per process. */
const ProbeDetail& probe_cached();

/* FFmpeg-level ... */
/* Direct-engine trials on `render_node` filling the VAAPI bits of `caps`
 * (rows[0..count) in codec table order); reason gets the trial trail. */
void run_hw_trials(const char* render_node, ucodec_codec_caps* caps, int count,
                   std::string* reason);

/* P1-10 selection rule, pure for tests: choose the VAAPI node for one
 * session. Empty/NULL requested = automatic (first node whose trial bit
 * for `codec` is set, else the first VAAPI-capable node). An explicit
 * node is never replaced by another one: an unknown path, a failed
 * vaInitialize or a missing codec trial is reported with the node
 * named. */
enum class NodePick {
    Ok,
    Absent,           /* explicit path not enumerated / no VAAPI node */
    CodecUnsupported, /* node is up, but the codec trial bit is 0 */
};

struct NodeChoice {
    NodePick pick = NodePick::Absent;
    int index = -1;     /* index into `nodes`; -1 when none */
    std::string reason; /* set for non-Ok picks (node named) */
};

NodeChoice choose_va_node(const std::vector<NodeCaps>& nodes,
                          const std::string& codec, bool encode,
                          const char* requested);

/* Per-session probe view: a copy of the cached probe with the VAAPI
 * render_node/driver and every codec row's VAAPI bits replaced by those
 * of the selected node. `requested` is ucodec_*_config.render_node
 * (NULL/"" = auto). When the explicit node cannot serve the shape, the
 * view records session_node_rejected/session_node_reason so the VA
 * gates say which node refused; has_vaapi keeps the machine-level
 * answer, so failure classification stays HW_FAILED, not NO_DEVICE. */
ProbeDetail probe_for_session(const char* requested, const std::string& codec,
                              bool encode);

} // namespace ucodec

#endif
