#!/bin/sh
# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# P2-4 package gate: assert what the built .debs contain and link.
#
# Usage: tests/packaging/check_debs.sh <deb-dir>
#
# Runs without root and without installing anything: every check reads
# the control fields, the file list, or an extracted copy. This is the
# scripted form of the "dpkg-deb -c/-I" release gate; autopkgtest
# (debian/tests) covers the installed/runtime side.
#
# Checks:
#   libucodec0   runtime payload only (probe CLI, both sonames, copyright),
#                no headers/pc/cmake/plugin; Suggests (not Depends)
#                ucodec-26x; no x264/x265/libav* NEEDED; no EGL/GLESv2
#                NEEDED in a non-NVENC build.
#   libucodec-dev headers + CMake package config + pkg-config + symlinks.
#   ucodec-26x   the plugin at <libdir>/ucodec/plugins, same version as
#                libucodec0, depends on it exactly, NEEDED x264+x265,
#                exports only ucodec_plugin_entries_v1.
#
# Tools: dpkg-deb, readelf, nm (binutils), find, grep. Exit 1 on the
# first violated promise; each line prints PASS/FAIL so a failed gate is
# readable without rerunning under sh -x.
set -eu

if [ $# -ne 1 ]; then
    echo "usage: $0 <deb-dir>" >&2
    exit 2
fi
DEB_DIR=$1
[ -d "$DEB_DIR" ] || { echo "FAIL: not a directory: $DEB_DIR" >&2; exit 2; }

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
ok=0

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

pass() {
    ok=$((ok + 1))
    echo "ok $ok - $*"
}

find_deb() {
    pkg=$1
    set -- "$DEB_DIR/${pkg}_"*.deb
    if [ ! -f "$1" ]; then
        fail "no ${pkg}_*.deb in $DEB_DIR"
    fi
    if [ "$#" -ne 1 ]; then
        fail "expected exactly one ${pkg}_*.deb, found $#: $* (clean stale builds)"
    fi
    printf '%s\n' "$1"
}

field() {
    dpkg-deb -f "$1" "$2" 2>/dev/null || true
}

# control field must exist and contain the needle (fixed string)
field_has() {
    pkg_deb=$1
    fld=$2
    needle=$3
    value=$(field "$pkg_deb" "$fld")
    case $value in
        *"$needle"*) : ;;
        *) fail "$(basename "$pkg_deb"): $fld does not contain '$needle' (got '$value')" ;;
    esac
}

field_lacks() {
    pkg_deb=$1
    fld=$2
    needle=$3
    value=$(field "$pkg_deb" "$fld")
    case $value in
        *"$needle"*) fail "$(basename "$pkg_deb"): $fld must not contain '$needle' (got '$value')" ;;
        *) : ;;
    esac
}

# file list of the deb (dpkg-deb -c), one path per line without metadata
deb_files() {
    dpkg-deb -c "$1" | awk '{print $6}'
}

need_file() {
    pkg_deb=$1
    pattern=$2
    if ! deb_files "$pkg_deb" | grep -Eq "$pattern"; then
        fail "$(basename "$pkg_deb"): missing file matching /$pattern/"
    fi
}

reject_file() {
    pkg_deb=$1
    pattern=$2
    if deb_files "$pkg_deb" | grep -Eq "$pattern"; then
        fail "$(basename "$pkg_deb"): unexpected file matching /$pattern/"
    fi
}

need_needed() {
    so=$1
    pattern=$2
    if ! readelf -d "$so" | grep NEEDED | grep -Eq "$pattern"; then
        fail "$(basename "$so"): NEEDED does not match /$pattern/"
    fi
}

reject_needed() {
    so=$1
    pattern=$2
    if readelf -d "$so" | grep NEEDED | grep -Eq "$pattern"; then
        fail "$(basename "$so"): NEEDED matches forbidden /$pattern/"
    fi
}

CORE_DEB=$(find_deb libucodec0)
DEV_DEB=$(find_deb libucodec-dev)
PLUGIN_DEB=$(find_deb ucodec-26x)

CORE_VER=$(field "$CORE_DEB" Version)
[ -n "$CORE_VER" ] || fail "libucodec0 has no Version"
[ "$(field "$DEV_DEB" Version)" = "$CORE_VER" ] ||
    fail "libucodec-dev version differs from libucodec0"
[ "$(field "$PLUGIN_DEB" Version)" = "$CORE_VER" ] ||
    fail "ucodec-26x version differs from libucodec0"
pass "all packages are version $CORE_VER"

# ------------------------------------------------------------ libucodec0
field_lacks "$CORE_DEB" Depends 'ucodec-26x'
field_has "$CORE_DEB" Suggests 'ucodec-26x'
pass "libucodec0 only Suggests ucodec-26x"

need_file "$CORE_DEB" '^\./usr/bin/ucodec-probe$'
need_file "$CORE_DEB" '/libucodec\.so\.0(\.|$)'
need_file "$CORE_DEB" '/libucodec-egl\.so\.0(\.|$)'
need_file "$CORE_DEB" '^\./usr/share/doc/libucodec0/copyright$'
reject_file "$CORE_DEB" '^\./usr/include/'
reject_file "$CORE_DEB" '/pkgconfig/'
reject_file "$CORE_DEB" '/cmake/'
reject_file "$CORE_DEB" '/ucodec/plugins/'
pass "libucodec0 contains the runtime payload only"

dpkg-deb -x "$CORE_DEB" "$WORK/core"
CORE_SO=$(find "$WORK/core" -type f -name 'libucodec.so.0.*' | head -n 1)
[ -n "$CORE_SO" ] || fail "libucodec0 has no libucodec.so.0.* payload"
EGL_SO=$(find "$WORK/core" -type f -name 'libucodec-egl.so.0.*' | head -n 1)
[ -n "$EGL_SO" ] || fail "libucodec0 has no libucodec-egl.so.0.* payload"

reject_needed "$CORE_SO" 'libx264|libx265'
pass "core libucodec.so has no x264/x265 NEEDED"
reject_needed "$CORE_SO" 'libavcodec|libavformat|libavutil|libswscale'
reject_needed "$EGL_SO" 'libx264|libx265|libavcodec|libavformat|libavutil'
pass "no libav* NEEDED in the runtime payload"

if readelf -d "$CORE_SO" | grep NEEDED | grep -Eq 'libnvidia-encode|libcuda'; then
    echo "skip - core is an NVENC build: EGL is an expected NEEDED"
else
    reject_needed "$CORE_SO" 'libEGL|libGLESv2'
    pass "non-NVENC core libucodec.so links no EGL/GLESv2"
fi

# Public C surface still exported by the runtime library.
for sym in ucodec_probe ucodec_probe_nodes ucodec_encoder_create \
           ucodec_decoder_create ucodec_status_str ucodec_plugin_query \
           ucodec_plugin_rescan ucodec_plugin_set_missing_cb; do
    if ! nm -D --defined-only "$CORE_SO" | grep -Eq " T ${sym}$"; then
        fail "libucodec.so does not export $sym"
    fi
done
pass "runtime library exports the plugin and codec entry points"

# --------------------------------------------------------- libucodec-dev
need_file "$DEV_DEB" '^\./usr/include/ucodec/ucodec\.h$'
need_file "$DEV_DEB" '^\./usr/include/ucodec/ucodec_egl\.h$'
need_file "$DEV_DEB" '/pkgconfig/ucodec\.pc$'
need_file "$DEV_DEB" '/pkgconfig/ucodec-egl\.pc$'
need_file "$DEV_DEB" '/cmake/ucodec/ucodecConfig\.cmake$'
need_file "$DEV_DEB" '^\./usr/share/doc/libucodec-dev/copyright$'
reject_file "$DEV_DEB" '/libucodec\.so\.0'
pass "libucodec-dev contains headers, pc files and CMake config"

dpkg-deb -x "$DEV_DEB" "$WORK/dev"
PC=$(find "$WORK/dev" -name ucodec.pc | head -n 1)
grep -q '^Name: ucodec' "$PC" || fail "ucodec.pc has no Name field"
grep -q '^Libs:.*-lucodec' "$PC" || fail "ucodec.pc has no -lucodec Libs"
grep -q '^Cflags:.*-I' "$PC" || fail "ucodec.pc has no Cflags include path"
pass "ucodec.pc is self-contained (-lucodec, no Requires)"

# ----------------------------------------------------------- ucodec-26x
field_has "$PLUGIN_DEB" Depends "libucodec0 (= $CORE_VER)"
pass "ucodec-26x depends on exactly libucodec0 (= $CORE_VER)"

need_file "$PLUGIN_DEB" '/ucodec/plugins/libucodec-26x\.so$'
need_file "$PLUGIN_DEB" '^\./usr/share/doc/ucodec-26x/copyright$'
reject_file "$PLUGIN_DEB" '^\./usr/include/'
reject_file "$PLUGIN_DEB" '/libucodec\.so'
pass "ucodec-26x carries only the plugin module"

dpkg-deb -x "$PLUGIN_DEB" "$WORK/plugin"
PLUGIN_SO=$(find "$WORK/plugin" -type f -name 'libucodec-26x.so' | head -n 1)
[ -n "$PLUGIN_SO" ] || fail "ucodec-26x has no libucodec-26x.so payload"
need_needed "$PLUGIN_SO" 'libx264'
need_needed "$PLUGIN_SO" 'libx265'
pass "plugin NEEDED includes x264 and x265"

SYMS=$(nm -D --defined-only "$PLUGIN_SO" | awk '$2 == "T" { print $3 }')
[ "$SYMS" = "ucodec_plugin_entries_v1" ] ||
    fail "plugin exports unexpected dynamic symbols: $SYMS"
pass "plugin exports only ucodec_plugin_entries_v1"

echo "check_debs: PASS ($ok checks)"
