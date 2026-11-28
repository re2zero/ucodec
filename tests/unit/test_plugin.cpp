// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* P0-4: GPL companion-plugin boundary.
 *
 * Two CTest entries run this binary with different environments:
 *   plugin_loaded   UCODEC_PLUGIN_PATH=<build>/plugins  UCODEC_EXPECT_PLUGIN=1
 *   plugin_missing  UCODEC_PLUGIN_PATH=<empty dir>      UCODEC_EXPECT_PLUGIN=0
 *
 * The loader caches its scan per process, so the two expectations must
 * be separate processes; this binary only asserts the one it was given.
 * The loaded case also checks the exported ABI directly, which proves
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

std::string plugin_path() {
    const char* env = std::getenv("UCODEC_PLUGIN_PATH");
    return env ? std::string(env) : std::string();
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

TEST(Plugin, ExportedEntryAbi) {
    if (!expect_plugin()) {
        GTEST_SKIP() << "plugin absent by design in this CTest entry";
    }
    const std::string dir = plugin_path();
    ASSERT_FALSE(dir.empty());
    const std::string so = dir + "/libucodec-26x.so";
    void* handle = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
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
