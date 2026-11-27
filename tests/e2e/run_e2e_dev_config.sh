#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E dev-package closed loop (S7): stage-install the build tree, then
# build a fresh consumer project against the staged prefix with plain
# find_package(ucodec) - no source tree, no codec/libva headers needed.
# Proves the dev payload is self-sufficient: package config + version
# file + headers + sonames.
#
# Gate:
#   - find_package(ucodec REQUIRED) succeeds; both imported targets
#     exist (ucodec::ucodec, ucodec::ucodec-egl)
#   - consumer compiles + links against the staged .so with the
#     installed headers only
#   - binary runs (LD_LIBRARY_PATH to the staged lib) and prints the
#     version macros via the probe reason accessor
#
# ASan builds: the consumer is compiled with matching sanitizer flags -
# a plain executable against an ASan .so dies at load ("ASan runtime
# does not come first in initial library list").
set -euo pipefail

BUILD_DIR="${1:?usage: run_e2e_dev_config.sh <binary-dir>}"

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

echo "E2E dev-config: staging install of $BUILD_DIR"
cmake --install "$BUILD_DIR" --prefix "$STAGE/usr" > /dev/null

# [[ ]] never glob-expands: locate the config with find (GNUInstallDirs
# may yield a multiarch lib dir), don't guess.
CONFIG="$(find "$STAGE/usr" -name ucodecConfig.cmake -print -quit)"
[[ -n "$CONFIG" ]] || { echo "FAIL: package config not staged"; exit 1; }

# Match the library's sanitizer flags so the consumer .so load works.
SAN_FLAGS=""
if grep -q '^UCODEC_ENABLE_ASAN:BOOL=ON$' "$BUILD_DIR/CMakeCache.txt"; then
    SAN_FLAGS="-fsanitize=address -fno-omit-frame-pointer"
fi

# The dev-package loop must link even when the codec dependencies live in
# extracted prefixes (UCODEC_SW_DEPS_PREFIX / UCODEC_CODEC_DEPS_PREFIX)
# rather than system paths: give the linker -rpath-link dirs for the
# built .so's NEEDED entries. System-only builds add nothing.
LINK_FLAGS="$SAN_FLAGS"
DEPS_LIB_PATH=""
for var in UCODEC_SW_DEPS_PREFIX UCODEC_CODEC_DEPS_PREFIX; do
    prefix="$(sed -n "s/^${var}:PATH=//p" "$BUILD_DIR/CMakeCache.txt")"
    if [[ -n "$prefix" ]]; then
        for libdir in "$prefix/usr/lib/x86_64-linux-gnu" "$prefix/usr/lib"; do
            if [[ -d "$libdir" ]]; then
                LINK_FLAGS+=" -Wl,-rpath-link,$libdir"
                DEPS_LIB_PATH="${DEPS_LIB_PATH:+$DEPS_LIB_PATH:}$libdir"
            fi
        done
    fi
done

CONS="$STAGE/consumer"
mkdir -p "$CONS/src"

cat > "$CONS/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.16)
project(ucodec_consumer C)
find_package(ucodec REQUIRED CONFIG)
if(NOT TARGET ucodec::ucodec OR NOT TARGET ucodec::ucodec-egl)
    message(FATAL_ERROR "imported targets missing from package config")
endif()
add_executable(consumer src/consumer.c)
target_link_libraries(consumer PRIVATE ucodec::ucodec ucodec::ucodec-egl)
EOF

cat > "$CONS/src/consumer.c" <<'EOF'
/* Dev-package consumer (S7): installed headers only, no build tree. */
#include <stdio.h>
#include <ucodec/ucodec.h>
#include <ucodec/ucodec_egl.h>

int main(void)
{
    /* Cheap, machine-independent checks: the accessors must exist and
     * the installed headers must carry the same version the package
     * config was generated from. */
    const char* reason = ucodec_probe_last_reason();
    if (reason == NULL)
        return 2;
    printf("consumer: ucodec %d.%d.%d, egl header ok\n",
           UCODEC_VERSION_MAJOR, UCODEC_VERSION_MINOR,
           UCODEC_VERSION_PATCH);
    return 0;
}
EOF

echo "E2E dev-config: building consumer against staged prefix"
cmake -S "$CONS" -B "$CONS/build" \
    -DCMAKE_PREFIX_PATH="$STAGE/usr" \
    -DCMAKE_C_FLAGS="$SAN_FLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="$LINK_FLAGS" > /dev/null
cmake --build "$CONS/build" > /dev/null

# GNUInstallDirs may yield a multiarch lib dir - locate it, don't guess.
LIBDIR="$(dirname "$(find "$STAGE/usr" -name 'libucodec.so.*' -print -quit)")"
[[ -n "$LIBDIR" ]] || { echo "FAIL: staged libucodec.so not found"; exit 1; }

# Staged lib first, then the build's codec dependency dirs, then the
# caller's paths (the test machines keep libopenh264 & co. outside the
# system paths).
RUN_ENV="LD_LIBRARY_PATH=$LIBDIR${DEPS_LIB_PATH:+:$DEPS_LIB_PATH}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
env $RUN_ENV "$CONS/build/consumer"
echo "E2E dev-config OK: find_package(ucodec) + headers + link + run closed"

# P2-1: the pkg-config leg proves the same contract for consumers that do
# not use CMake. The .pc prefix must follow the staged tree (relocatable
# ${pcfiledir} anchor), not the configure-time prefix.
PKGCONFIG_DIR="$(dirname "$(find "$STAGE/usr" -name ucodec.pc -print -quit)")"
[[ -n "$PKGCONFIG_DIR" && -d "$PKGCONFIG_DIR" ]] || {
    echo "FAIL: staged ucodec.pc not found"; exit 1; }
export PKG_CONFIG_PATH="$PKGCONFIG_DIR${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
for pc in ucodec ucodec-egl; do
    pkg-config --exists "$pc" || {
        echo "FAIL: pkg-config cannot resolve $pc"; exit 1; }
    ver="$(pkg-config --modversion "$pc")"
    echo "E2E dev-config: pkg-config $pc $ver"
done
PCPREFIX="$(pkg-config --variable=prefix ucodec)"
[[ "$(realpath -m "$PCPREFIX")" == "$(realpath -m "$STAGE/usr")" ]] || {
    echo "FAIL: pkg-config prefix $PCPREFIX is not the staged prefix"; exit 1; }

PC_CFLAGS="$(pkg-config --cflags ucodec ucodec-egl)"
PC_LIBS="$(pkg-config --libs ucodec ucodec-egl)"
echo "E2E dev-config: pkg-config cflags=[$PC_CFLAGS] libs=[$PC_LIBS]"
cc $SAN_FLAGS $PC_CFLAGS "$CONS/src/consumer.c" -o "$CONS/consumer-pc" \
    $PC_LIBS $LINK_FLAGS
env $RUN_ENV "$CONS/consumer-pc"
echo "E2E dev-config OK: pkg-config(ucodec, ucodec-egl) + link + run closed"
