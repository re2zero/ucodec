// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Runtime loader for the optional GPL companion plugins.
 *
 * Search order:
 *   1. UCODEC_PLUGIN_PATH (colon-separated directories)
 *   2. $XDG_DATA_HOME/ucodec/plugins (or ~/.local/share/...)
 *   3. <dir-of-libucodec>/ucodec/plugins   (installed layout)
 *   4. <dir-of-libucodec>/plugins          (build tree)
 *
 * A missing plugin is normal: the registry keeps a placeholder row for
 * "x264"/"x265" that refuses with UNSUPPORTED + a reason, so chains and
 * forced-SW sessions degrade honestly. A present-but-broken plugin is
 * logged and skipped; it never takes the process down.
 *
 * The public query/rescan/callback API lets an application own plugin
 * download and update policy: the library never performs network I/O.
 * Plugins are never unloaded; rescan only adds newly installed ids. */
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
#include <deque>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ucodec {

namespace {

struct PluginRequirement {
    const char* engine_id;
    const char* codec;
    const char* package;
    const char* module;
};

const PluginRequirement kRequirements[] = {
    {"x264", "h264", "ucodec-26x", "libucodec-26x.so"},
    {"x265", "hevc", "ucodec-26x", "libucodec-26x.so"},
};

struct LoadedEntry {
    PluginEntryV1 entry;
    std::string path;
    std::string package;
    std::string module;
};

/* Guarded by g_mutex. Descriptors/entries live in deques so returning
 * pointers stay stable across rescans (plugins are never unloaded). */
std::mutex g_mutex;
bool g_scanned = false;
std::deque<LoadedEntry> g_entries;
std::deque<std::unique_ptr<EngineDesc>> g_descs;
std::vector<void*> g_handles;
ucodec_plugin_missing_cb g_missing_cb = nullptr;
void* g_missing_user = nullptr;

const PluginRequirement* requirement_for(const char* id) {
    if (!id) return nullptr;
    for (const PluginRequirement& req : kRequirements)
        if (std::strcmp(req.engine_id, id) == 0) return &req;
    return nullptr;
}

std::string basename_of(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

/* libucodec-26x.so -> ucodec-26x. The package convention is part of the
 * plugin ABI documentation (DESIGN-ENGINES). */
std::string package_from_module(const std::string& module) {
    std::string package = module;
    if (package.rfind("lib", 0) == 0) package.erase(0, 3);
    const size_t dot = package.find(".so");
    if (dot != std::string::npos) package.erase(dot);
    return package;
}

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

void append_user_dirs(std::vector<std::string>* dirs) {
    /* XDG base-directory spec: relative XDG_DATA_HOME is ignored. */
    const char* xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && xdg[0] == '/') {
        dirs->push_back(std::string(xdg) + "/ucodec/plugins");
        return;
    }
    const char* home = std::getenv("HOME");
    if (home && home[0] == '/')
        dirs->push_back(std::string(home) + "/.local/share/ucodec/plugins");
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

/* Callers hold g_mutex. */
bool already_loaded(const char* id) {
    for (const LoadedEntry& e : g_entries)
        if (std::strcmp(e.entry.id, id) == 0) return true;
    return false;
}

/* Callers hold g_mutex. */
bool path_loaded(const std::string& path) {
    for (const LoadedEntry& e : g_entries)
        if (e.path == path) return true;
    return false;
}

/* Callers hold g_mutex. */
void load_one(const std::string& path) {
    if (path_loaded(path)) return;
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
    const std::string module = basename_of(path);
    const std::string package = package_from_module(module);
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
        g_entries.push_back({e, path, package, module});
        auto desc = std::make_unique<EngineDesc>();
        desc->id = g_entries.back().entry.id;
        desc->kind = EngineKind::Software;
        desc->path = UCODEC_PATH_SW;
        desc->create_encoder = &plugin_enc_create;
        g_descs.push_back(std::move(desc));
        used = true;
        ULOG_INFO("plugin: loaded engine '%s' from %s", e.id, path.c_str());
    }
    if (used)
        g_handles.push_back(handle);
    else
        dlclose(handle);
}

/* Callers hold g_mutex. */
void scan_locked() {
    std::vector<std::string> dirs;
    append_env_dirs(&dirs);
    append_user_dirs(&dirs);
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
    g_scanned = true;
}

/* Callers hold g_mutex. */
const LoadedEntry* find_entry_locked(const char* id) {
    for (const LoadedEntry& e : g_entries)
        if (std::strcmp(e.entry.id, id) == 0) return &e;
    return nullptr;
}

std::unique_ptr<IEncoderImpl> plugin_enc_create(
    const char* id, const EncConfig& cfg, const ProbeDetail&,
    std::string* reason, ucodec_status* status) {
    PluginEntryV1 entry{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_scanned) scan_locked();
        if (const LoadedEntry* loaded = find_entry_locked(id)) {
            entry = loaded->entry;
            found = true;
        }
    }
    if (!found || !entry.create_encoder) {
        if (reason)
            *reason = std::string("GPL plugin engine '") + (id ? id : "?") +
                      "' is not loaded";
        if (status) *status = UCODEC_ERR_UNSUPPORTED;
        return nullptr;
    }
    const PluginEncConfig pc = to_plugin_config(cfg);
    char buf[512] = {0};
    int st = UCODEC_ERR_SW_FAILED;
    IEncoderImpl* raw = entry.create_encoder(pc, buf, sizeof(buf), &st);
    if (!raw) {
        if (reason)
            *reason = buf[0] ? std::string(buf)
                             : std::string("plugin create failed");
        if (status) *status = static_cast<ucodec_status>(st);
        return nullptr;
    }
    return std::unique_ptr<IEncoderImpl>(raw);
}

ucodec_status plugin_query_impl(const char* engine_id,
                                ucodec_plugin_info* info) {
    if (!engine_id || !info) return UCODEC_ERR_INVALID_ARG;
    std::memset(info, 0, sizeof(*info));
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_scanned) scan_locked();
    if (const LoadedEntry* loaded = find_entry_locked(engine_id)) {
        info->abi_version = loaded->entry.abi_version;
        info->engine_id = loaded->entry.id;
        info->codec = loaded->entry.codec ? loaded->entry.codec : "";
        info->package = loaded->package.c_str();
        info->module = loaded->module.c_str();
        info->loaded_path = loaded->path.c_str();
        info->loaded = 1;
        return UCODEC_OK;
    }
    const PluginRequirement* req = requirement_for(engine_id);
    if (!req) return UCODEC_ERR_UNSUPPORTED;
    info->abi_version = kPluginAbiVersion;
    info->engine_id = req->engine_id;
    info->codec = req->codec;
    info->package = req->package;
    info->module = req->module;
    info->loaded_path = nullptr;
    info->loaded = 0;
    return UCODEC_OK;
}

ucodec_status plugin_rescan_impl() {
    std::lock_guard<std::mutex> lock(g_mutex);
    scan_locked();
    return UCODEC_OK;
}

ucodec_status plugin_set_missing_cb_impl(ucodec_plugin_missing_cb cb,
                                         void* user) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_missing_cb = cb;
    g_missing_user = user;
    return UCODEC_OK;
}

} // namespace

const EngineDesc* find_plugin_engine(const char* id) {
    if (!id) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_scanned) scan_locked();
    for (const std::unique_ptr<EngineDesc>& d : g_descs)
        if (std::strcmp(d->id, id) == 0) return d.get();
    return nullptr;
}

void notify_plugin_missing(const char* id) {
    if (!id) return;
    ucodec_plugin_missing_cb cb = nullptr;
    void* user = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        cb = g_missing_cb;
        user = g_missing_user;
    }
    if (!cb) return;
    const PluginRequirement* req = requirement_for(id);
    cb(id, req ? req->codec : "", req ? req->package : "",
       req ? req->module : "", user);
}

} // namespace ucodec

extern "C" UCODEC_API ucodec_status
ucodec_plugin_query(const char* engine_id, ucodec_plugin_info* info) {
    return ucodec::plugin_query_impl(engine_id, info);
}

extern "C" UCODEC_API ucodec_status ucodec_plugin_rescan(void) {
    return ucodec::plugin_rescan_impl();
}

extern "C" UCODEC_API ucodec_status
ucodec_plugin_set_missing_cb(ucodec_plugin_missing_cb cb, void* user) {
    return ucodec::plugin_set_missing_cb_impl(cb, user);
}
