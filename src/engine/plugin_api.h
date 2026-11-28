// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Companion-plugin ABI (x264/x265 GPL plugins).
 *
 * The core library never links x264/x265. A separate GPL plugin shared
 * object exports `ucodec_plugin_entries_v1`; the core dlopens it and
 * wraps the returned C++ encoder instances. Plugin and core are built
 * from the same tree/toolchain, so the C++ types in this ABI are a
 * deliberate internal contract, not a third-party stable ABI.
 *
 * Loading a GPL plugin makes the combined process GPL-3.0-or-later; the
 * core library itself remains LGPL-3.0-or-later and has no NEEDED entry
 * for libx264/libx265. */
#ifndef UCODEC_SRC_ENGINE_PLUGIN_API_H
#define UCODEC_SRC_ENGINE_PLUGIN_API_H

#include "ucodec/ucodec.h"

#include <cstddef>
#include <cstdint>

namespace ucodec {

class IEncoderImpl;

constexpr uint32_t kPluginAbiVersion = 1;
static_assert(kPluginAbiVersion == UCODEC_PLUGIN_ABI_VERSION,
              "public plugin ABI macro drifted");
constexpr const char* kPluginEntrySymbol = "ucodec_plugin_entries_v1";

/* POD view of EncConfig for the plugin boundary. Strings/arrays are
 * owned by the caller and valid for the duration of create_encoder. */
struct PluginEncConfig {
    const char* codec = nullptr;
    int width = 0;
    int height = 0;
    int fps = 0;
    int64_t bitrate = 0;
    int low_latency = 0;
    int bit_depth = 8;
    int has_sw_tuning = 0;
    const char* preset = nullptr;
    int threads = 0;
    int lookahead = -1;
    int bframes = -1;
    int vbv_ms = -1;
    int has_color = 0;
    ucodec_color_info color{};
    const char* const* sw_ll_opts = nullptr;
    const char* const* sw_rec_opts = nullptr;
};

using PluginCreateEncoderFn = IEncoderImpl* (*)(
    const PluginEncConfig& cfg, char* reason, size_t reason_cap, int* status);

struct PluginEntryV1 {
    uint32_t abi_version = kPluginAbiVersion;
    const char* id = nullptr;
    const char* codec = nullptr;
    PluginCreateEncoderFn create_encoder = nullptr;
};

/* Exported by the plugin:
 *   extern "C" const PluginEntryV1* ucodec_plugin_entries_v1(size_t* n);
 */
using PluginEntriesFn = const PluginEntryV1* (*)(size_t* count);

#if defined(__GNUC__)
#define UCODEC_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define UCODEC_PLUGIN_EXPORT
#endif

} // namespace ucodec

#endif
