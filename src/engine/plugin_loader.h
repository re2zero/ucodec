// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Runtime lookup of companion GPL plugins. The codec table still names
 * "x264"/"x265"; when the plugin is absent the registry exposes a
 * placeholder row that refuses with UNSUPPORTED + a reason instead of
 * reporting table drift. */
#ifndef UCODEC_SRC_ENGINE_PLUGIN_LOADER_H
#define UCODEC_SRC_ENGINE_PLUGIN_LOADER_H

namespace ucodec {

struct EngineDesc;

/* nullptr when no loaded plugin owns this id. */
const EngineDesc* find_plugin_engine(const char* id);

/* Invoke the application's missing-plugin handler, if one is set. Called
 * after a plugin-backed engine refused create (no loader lock held). */
void notify_plugin_missing(const char* id);

} // namespace ucodec

#endif
