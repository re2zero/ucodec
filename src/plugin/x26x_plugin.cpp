// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* GPL companion plugin: x264/x265 software encoders.
 *
 * This shared object links libx264/libx265 and is distributed as the
 * separate ucodec-26x package (GPL-3.0-or-later). The core
 * libucodec shared object never links it; it dlopens the plugin only
 * when the application/user installed it explicitly. Loading this
 * plugin makes the combined process GPL-3.0-or-later.
 *
 * The entry ABI is the internal companion contract in
 * engine/plugin_api.h: plugin and core are built from the same source
 * tree/toolchain. */
#include "../encode/encoder_impl.h"
#include "../engine/plugin_api.h"

#include <cstdio>
#include <string>

namespace {

ucodec::EncConfig to_core_config(const ucodec::PluginEncConfig& pc) {
    ucodec::EncConfig cfg;
    if (pc.codec) cfg.codec = pc.codec;
    cfg.width = pc.width;
    cfg.height = pc.height;
    cfg.fps = pc.fps;
    cfg.bitrate = pc.bitrate;
    cfg.low_latency = pc.low_latency != 0;
    cfg.bit_depth = pc.bit_depth;
    cfg.sw_tuning.has = pc.has_sw_tuning != 0;
    if (pc.preset) cfg.sw_tuning.preset = pc.preset;
    cfg.sw_tuning.threads = pc.threads;
    cfg.sw_tuning.lookahead = pc.lookahead;
    cfg.sw_tuning.bframes = pc.bframes;
    cfg.sw_tuning.vbv_ms = pc.vbv_ms;
    cfg.has_color = pc.has_color != 0;
    cfg.color = pc.color;
    cfg.sw_ll_opts = pc.sw_ll_opts;
    cfg.sw_rec_opts = pc.sw_rec_opts;
    return cfg;
}

void set_reason(const std::string& text, char* out, size_t cap) {
    if (out && cap) std::snprintf(out, cap, "%s", text.c_str());
}

ucodec::IEncoderImpl* create_x264(const ucodec::PluginEncConfig& pc,
                                  char* reason, size_t cap, int* status) {
    const ucodec::EncConfig cfg = to_core_config(pc);
    std::string why;
    ucodec_status st = UCODEC_ERR_SW_FAILED;
    auto impl = ucodec::create_x264_encoder(cfg, &why, &st);
    if (!impl) {
        set_reason(why, reason, cap);
        if (status) *status = static_cast<int>(st);
        return nullptr;
    }
    return impl.release();
}

ucodec::IEncoderImpl* create_x265(const ucodec::PluginEncConfig& pc,
                                  char* reason, size_t cap, int* status) {
    const ucodec::EncConfig cfg = to_core_config(pc);
    std::string why;
    ucodec_status st = UCODEC_ERR_SW_FAILED;
    auto impl = ucodec::create_x265_encoder(cfg, &why, &st);
    if (!impl) {
        set_reason(why, reason, cap);
        if (status) *status = static_cast<int>(st);
        return nullptr;
    }
    return impl.release();
}

} // namespace

extern "C" UCODEC_PLUGIN_EXPORT const ucodec::PluginEntryV1*
ucodec_plugin_entries_v1(size_t* count) {
    static const ucodec::PluginEntryV1 entries[] = {
        {ucodec::kPluginAbiVersion, "x264", "h264", &create_x264},
        {ucodec::kPluginAbiVersion, "x265", "hevc", &create_x265},
    };
    if (count) *count = sizeof(entries) / sizeof(entries[0]);
    return entries;
}
