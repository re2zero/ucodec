// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Live-handle registry: lets public API entry points reject pointers that
 * were never created by us or already destroyed, without dereferencing
 * them (UB on freed memory). Not a lifetime owner; sessions register on
 * create and unregister on destroy.
 *
 * Caveat (documented, acceptable): a destroyed pointer whose memory was
 * already reused by a *new* session is indistinguishable from the new
 * session - same as any opaque-handle C API. */
#ifndef UCODEC_SRC_COMMON_HANDLE_REGISTRY_H
#define UCODEC_SRC_COMMON_HANDLE_REGISTRY_H

namespace ucodec {

void handle_registry_add(void* handle);
void handle_registry_remove(void* handle);
bool handle_registry_contains(const void* handle);

} // namespace ucodec

#endif
