// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* P0-4: GPL companion-plugin boundary.
 *
 * Three CTest entries run this binary with different environments:
 *   plugin_loaded    UCODEC_PLUGIN_PATH=<build>/plugins      EXPECT=1
 *   plugin_missing   UCODEC_PLUGIN_PATH=<empty dir>          EXPECT=0
 *   plugin_user_dir  XDG_DATA_HOME=<build>/xdg-data          EXPECT=1
 *
 * The loader caches its scan per process, so the expectations must be
 * separate processes; this binary only asserts the one it was given.
 * The loaded cases also check the exported ABI directly, which proves
 * the plugin is a real dlopen target and not a static fallback. */
#include "common/probe.h"
#include "engine/engine_registry.h"
#include "engine/plugin_api.h"

#include <dlfcn.h>
#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

namespace {

bool expect_plugin() {
    const char* env = std::getenv("UCODEC_EXPECT_PLUGIN");
    return env && std::strcmp(env, "1") == 0;
}

bool expect_user_dir() {
    const char* env = std::getenv("UCODEC_EXPECT_USER_DIR");
    return env && std::strcmp(env, "1") == 0;
}

struct MissingCapture {
    int calls = 0;
    std::string engine;
    std::string codec;
    std::string package;
    std::string module;
};

void missing_cb(const char* engine, const char* codec, const char* package,
                const char* module, void* user) {
    auto* capture = static_cast<MissingCapture*>(user);
    ++capture->calls;
    capture->engine = engine ? engine : "";
    capture->codec = codec ? codec : "";
    capture->package = package ? package : "";
    capture->module = module ? module : "";
}

std::unique_ptr<ucodec::IEncoderImpl> create_x264(std::string* reason,
                                                  ucodec_status* status) {
    const ucodec::EngineDesc* desc = ucodec::find_engine("x264");
    if (!desc || !desc->create_encoder) {
        *status = UCODEC_ERR_INTERNAL;
        return nullptr;
    }
    ucodec::EncConfig cfg;
    cfg.codec = "h264";
    cfg.width = 64;
    cfg.height = 64;
    cfg.fps = 30;
    cfg.bitrate = 500000;
    cfg.prefer_hw = false;
    ucodec::ProbeDetail probe{};
    return desc->create_encoder("x264", cfg, probe, reason, status);
}

TEST(Plugin, RegistryRowReflectsInstallation) {
    const ucodec::EngineDesc* desc = ucodec::find_engine("x264");
    ASSERT_NE(desc, nullptr);
    ASSERT_NE(desc->create_encoder, nullptr);
    EXPECT_EQ(desc->kind, ucodec::EngineKind::Software);

    std::string reason;
    ucodec_status status = UCODEC_OK;
    std::unique_ptr<ucodec::IEncoderImpl> impl = create_x264(&reason, &status);
    if (expect_plugin()) {
        ASSERT_NE(impl, nullptr) << reason;
        EXPECT_STREQ(impl->engine_id(), "x264");
    } else {
        EXPECT_EQ(impl, nullptr);
        EXPECT_EQ(status, UCODEC_ERR_UNSUPPORTED);
        EXPECT_NE(reason.find("ucodec-26x"), std::string::npos) << reason;
    }
}

TEST(Plugin, QueryReportsMetadata) {
    ucodec_plugin_info info{};
    ASSERT_EQ(ucodec_plugin_query("x264", &info), UCODEC_OK);
    EXPECT_EQ(info.abi_version, UCODEC_PLUGIN_ABI_VERSION);
    EXPECT_STREQ(info.engine_id, "x264");
    EXPECT_STREQ(info.codec, "h264");
    EXPECT_STREQ(info.package, "ucodec-26x");
    EXPECT_STREQ(info.module, "libucodec-26x.so");
    if (expect_plugin()) {
        EXPECT_EQ(info.loaded, 1);
        ASSERT_NE(info.loaded_path, nullptr);
        const std::string path(info.loaded_path);
        EXPECT_NE(path.find("libucodec-26x.so"), std::string::npos);
        if (expect_user_dir()) {
            EXPECT_NE(path.find("xdg-data"), std::string::npos) << path;
        }
    } else {
        EXPECT_EQ(info.loaded, 0);
        EXPECT_EQ(info.loaded_path, nullptr);
    }

    ucodec_plugin_info unknown{};
    unknown.loaded = 1; /* query must zero on refusal */
    EXPECT_EQ(ucodec_plugin_query("no-such-plugin", &unknown),
              UCODEC_ERR_UNSUPPORTED);
    EXPECT_EQ(unknown.loaded, 0);
    EXPECT_EQ(ucodec_plugin_query(nullptr, &unknown), UCODEC_ERR_INVALID_ARG);
    EXPECT_EQ(ucodec_plugin_query("x264", nullptr), UCODEC_ERR_INVALID_ARG);
    EXPECT_EQ(ucodec_plugin_rescan(), UCODEC_OK);
}

TEST(Plugin, MissingCallbackReflectsInstallation) {
    MissingCapture capture;
    ASSERT_EQ(ucodec_plugin_set_missing_cb(&missing_cb, &capture), UCODEC_OK);

    std::string reason;
    ucodec_status status = UCODEC_OK;
    std::unique_ptr<ucodec::IEncoderImpl> impl = create_x264(&reason, &status);
    if (expect_plugin()) {
        ASSERT_NE(impl, nullptr) << reason;
        EXPECT_EQ(capture.calls, 0);
    } else {
        EXPECT_EQ(impl, nullptr);
        EXPECT_EQ(status, UCODEC_ERR_UNSUPPORTED);
        EXPECT_EQ(capture.calls, 1);
        EXPECT_EQ(capture.engine, "x264");
        EXPECT_EQ(capture.codec, "h264");
        EXPECT_EQ(capture.package, "ucodec-26x");
        EXPECT_EQ(capture.module, "libucodec-26x.so");
    }
    EXPECT_EQ(ucodec_plugin_set_missing_cb(nullptr, nullptr), UCODEC_OK);
}

TEST(Plugin, ExportedEntryAbi) {
    if (!expect_plugin()) {
        GTEST_SKIP() << "plugin absent by design in this CTest entry";
    }
    ucodec_plugin_info info{};
    ASSERT_EQ(ucodec_plugin_query("x264", &info), UCODEC_OK);
    ASSERT_EQ(info.loaded, 1);
    ASSERT_NE(info.loaded_path, nullptr);
    void* handle = dlopen(info.loaded_path, RTLD_NOW | RTLD_LOCAL);
    ASSERT_NE(handle, nullptr) << dlerror();

    auto entries_fn = reinterpret_cast<ucodec::PluginEntriesFn>(
        dlsym(handle, ucodec::kPluginEntrySymbol));
    ASSERT_NE(entries_fn, nullptr) << dlerror();
    size_t count = 0;
    const ucodec::PluginEntryV1* entries = entries_fn(&count);
    ASSERT_NE(entries, nullptr);
    ASSERT_EQ(count, 2u);
    EXPECT_STREQ(entries[0].id, "x264");
    EXPECT_STREQ(entries[0].codec, "h264");
    EXPECT_STREQ(entries[1].id, "x265");
    EXPECT_STREQ(entries[1].codec, "hevc");
    for (size_t i = 0; i < count; ++i) {
        EXPECT_EQ(entries[i].abi_version, ucodec::kPluginAbiVersion);
        EXPECT_NE(entries[i].create_encoder, nullptr);
    }
    dlclose(handle);
}

TEST(Plugin, PublicSoftwareCreateMatchesInstallation) {
    for (const char* codec : {"h264", "hevc"}) {
        ucodec_enc_config cfg{};
        cfg.codec = codec;
        cfg.width = 64;
        cfg.height = 64;
        cfg.fps = 30;
        cfg.bitrate = 500000;
        cfg.prefer_hw = 0;
        cfg.allow_sw_fallback = 1;
        ucodec_encoder* enc = nullptr;
        const ucodec_status st = ucodec_encoder_create(&cfg, &enc);
        if (expect_plugin()) {
            ASSERT_EQ(st, UCODEC_OK) << codec;
            ASSERT_NE(enc, nullptr) << codec;
            EXPECT_EQ(ucodec_encoder_get_path(enc), UCODEC_PATH_SW);
            ucodec_encoder_destroy(enc);
        } else {
            EXPECT_EQ(st, UCODEC_ERR_UNSUPPORTED) << codec;
            EXPECT_EQ(enc, nullptr) << codec;
        }
    }
}

} // namespace
