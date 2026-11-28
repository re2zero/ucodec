// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "handle_registry.h"

#include <mutex>
#include <unordered_set>

namespace ucodec {

namespace {
std::mutex g_mutex;
std::unordered_set<const void*>& registry() {
    static std::unordered_set<const void*> set;
    return set;
}
} // namespace

void handle_registry_add(void* handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    registry().insert(handle);
}

void handle_registry_remove(void* handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    registry().erase(handle);
}

bool handle_registry_contains(const void* handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return registry().count(handle) != 0;
}

} // namespace ucodec
