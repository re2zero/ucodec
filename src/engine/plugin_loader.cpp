// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Runtime loader for the optional GPL companion plugins.
 *
 * Search order:
 *   1. UCODEC_PLUGIN_PATH (colon-separated directories)
 *   2. <dir-of-libucodec>/ucodec/plugins   (installed layout)
 *   3. <dir-of-libucodec>/plugins          (build tree)
 *
 * A missing plugin is normal: the registry keeps a placeholder row for
 * "x264"/"x265" that refuses with UNSUPPORTED + a reason, so chains and
 * forced-SW sessions degrade honestly. A present-but-broken plugin is
 * logged and skipped; it never takes the process down. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "plugin_loader.h"

#include "engine_registry.h"
#include "plugin_api.h"

#include "../common/uc_log.h"

#include <dlfcn.h>

#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string>
#include <vector>

namespace ucodec {

namespace {

struct LoadedEntry {
    PluginEntryV1 entry;
};

std::once_flag g_once;
std::vector<LoadedEntry> g_entries;
std::vector<EngineDesc> g_descs;
std::vector<void*> g_handles;

std::unique_ptr<IEncoderImpl> plugin_enc_create(
    const char* id, const EncConfig& cfg, const ProbeDetail&,
    std::string* reason, ucodec_status* status);

PluginEncConfig to_plugin_config(const EncConfig& cfg) {
    PluginEncConfig p;
    p.codec = cfg.codec.c_str();
    p.width = cfg.width;
    p.height = cfg.height;
    p.fps = cfg.fps;
    p.bitrate = cfg.bitrate;
    p.low_latency = cfg.low_latency ? 1 : 0;
    p.bit_depth = cfg.bit_depth;
    p.has_sw_tuning = cfg.sw_tuning.has ? 1 : 0;
    p.preset = cfg.sw_tuning.has && !cfg.sw_tuning.preset.empty()
                   ? cfg.sw_tuning.preset.c_str()
                   : nullptr;
    p.threads = cfg.sw_tuning.threads;
    p.lookahead = cfg.sw_tuning.lookahead;
    p.bframes = cfg.sw_tuning.bframes;
    p.vbv_ms = cfg.sw_tuning.vbv_ms;
    p.has_color = cfg.has_color ? 1 : 0;
    p.color = cfg.color;
    p.sw_ll_opts = cfg.sw_ll_opts;
    p.sw_rec_opts = cfg.sw_rec_opts;
    return p;
}

void append_env_dirs(std::vector<std::string>* dirs) {
    const char* env = std::getenv("UCODEC_PLUGIN_PATH");
    if (!env || !*env) return;
    const std::string all(env);
    size_t start = 0;
    while (start <= all.size()) {
        const size_t sep = all.find(':', start);
        const std::string dir =
            all.substr(start, sep == std::string::npos ? std::string::npos
                                                       : sep - start);
        if (!dir.empty()) dirs->push_back(dir);
        if (sep == std::string::npos) break;
        start = sep + 1;
    }
}

void append_library_dirs(std::vector<std::string>* dirs) {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(&ucodec_status_str), &info) ||
        !info.dli_fname)
        return;
    const std::string lib(info.dli_fname);
    const size_t slash = lib.find_last_of('/');
    const std::string dir =
        slash == std::string::npos ? std::string(".") : lib.substr(0, slash);
    dirs->push_back(dir + "/ucodec/plugins");
    dirs->push_back(dir + "/plugins");
}

bool already_loaded(const char* id) {
    for (const LoadedEntry& e : g_entries)
        if (std::strcmp(e.entry.id, id) == 0) return true;
    return false;
}

void load_one(const std::string& path) {
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        ULOG_WARN("plugin: %s: %s", path.c_str(), dlerror());
        return;
    }
    auto entries_fn = reinterpret_cast<PluginEntriesFn>(
        dlsym(handle, kPluginEntrySymbol));
    if (!entries_fn) {
        ULOG_WARN("plugin: %s: missing %s", path.c_str(), kPluginEntrySymbol);
        dlclose(handle);
        return;
    }
    size_t count = 0;
    const PluginEntryV1* entries = entries_fn(&count);
    if (!entries || count == 0) {
        ULOG_WARN("plugin: %s: no entries", path.c_str());
        dlclose(handle);
        return;
    }
    bool used = false;
    for (size_t i = 0; i < count; ++i) {
        const PluginEntryV1& e = entries[i];
        if (e.abi_version != kPluginAbiVersion) {
            ULOG_WARN("plugin: %s: entry %zu abi %u != %u", path.c_str(), i,
                      e.abi_version, kPluginAbiVersion);
            continue;
        }
        if (!e.id || !e.create_encoder) {
            ULOG_WARN("plugin: %s: entry %zu incomplete", path.c_str(), i);
            continue;
        }
        if (already_loaded(e.id)) {
            ULOG_WARN("plugin: %s: duplicate engine id '%s'", path.c_str(),
                      e.id);
            continue;
        }
        g_entries.push_back({e});
        used = true;
        ULOG_INFO("plugin: loaded engine '%s' from %s", e.id, path.c_str());
    }
    if (used)
        g_handles.push_back(handle);
    else
        dlclose(handle);
}

void load_plugins_once() {
    std::vector<std::string> dirs;
    append_env_dirs(&dirs);
    append_library_dirs(&dirs);

    std::vector<std::string> seen_dirs;
    for (const std::string& dir : dirs) {
        if (dir.empty()) continue;
        bool duplicate = false;
        for (const std::string& s : seen_dirs)
            if (s == dir) duplicate = true;
        if (duplicate) continue;
        seen_dirs.push_back(dir);

        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        while (dirent* ent = readdir(d)) {
            const std::string name(ent->d_name);
            if (name == "." || name == "..") continue;
            if (name.find(".so") == std::string::npos) continue;
            load_one(dir + "/" + name);
        }
        closedir(d);
    }

    g_descs.reserve(g_entries.size());
    for (const LoadedEntry& e : g_entries) {
        EngineDesc desc{};
        desc.id = e.entry.id;
        desc.kind = EngineKind::Software;
        desc.path = UCODEC_PATH_SW;
        desc.create_encoder = &plugin_enc_create;
        g_descs.push_back(desc);
    }
}

const PluginEntryV1* find_entry(const char* id) {
    for (const LoadedEntry& e : g_entries)
        if (std::strcmp(e.entry.id, id) == 0) return &e.entry;
    return nullptr;
}

std::unique_ptr<IEncoderImpl> plugin_enc_create(
    const char* id, const EncConfig& cfg, const ProbeDetail&,
    std::string* reason, ucodec_status* status) {
    const PluginEntryV1* entry = find_entry(id);
    if (!entry || !entry->create_encoder) {
        if (reason)
            *reason = std::string("GPL plugin engine '") + (id ? id : "?") +
                      "' is not loaded";
        if (status) *status = UCODEC_ERR_UNSUPPORTED;
        return nullptr;
    }
    const PluginEncConfig pc = to_plugin_config(cfg);
    char buf[512] = {0};
    int st = UCODEC_ERR_SW_FAILED;
    IEncoderImpl* raw = entry->create_encoder(pc, buf, sizeof(buf), &st);
    if (!raw) {
        if (reason)
            *reason = buf[0] ? std::string(buf) : std::string("plugin create failed");
        if (status) *status = static_cast<ucodec_status>(st);
        return nullptr;
    }
    return std::unique_ptr<IEncoderImpl>(raw);
}

} // namespace

const EngineDesc* find_plugin_engine(const char* id) {
    if (!id) return nullptr;
    std::call_once(g_once, load_plugins_once);
    for (const EngineDesc& d : g_descs)
        if (std::strcmp(d.id, id) == 0) return &d;
    return nullptr;
}

} // namespace ucodec
