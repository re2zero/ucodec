#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# P2-1 ABI gate: the dynamic symbol table of the two shipped libraries is
# exactly the public C surface. Any leaked C++ symbol (ucodec::*, vtables,
# template instantiations) or accidentally exported helper fails the gate.
#
# The expected lists are the declarations in include/ucodec/ucodec.h and
# include/ucodec/ucodec_egl.h; update them in the same change that adds a
# public entry point.
set -euo pipefail

LIB="${1:?usage: check_exports.sh <libucodec.so> <libucodec-egl.so>}"
EGL="${2:?usage: check_exports.sh <libucodec.so> <libucodec-egl.so>}"

expected_core=$(cat <<'EOF'
ucodec_decoder_create
ucodec_decoder_decode
ucodec_decoder_destroy
ucodec_decoder_flush
ucodec_decoder_get_color_info
ucodec_decoder_get_path
ucodec_decoder_get_path_reason
ucodec_decoder_set_dmabuf_cb
ucodec_decoder_set_ram_cb
ucodec_decoder_set_threads
ucodec_encoder_create
ucodec_encoder_destroy
ucodec_encoder_encode_dmabuf
ucodec_encoder_encode_ram
ucodec_encoder_flush
ucodec_encoder_get_path
ucodec_encoder_get_path_reason
ucodec_encoder_request_keyframe
ucodec_encoder_set_bitrate
ucodec_encoder_set_color_info
ucodec_encoder_set_sw_tuning
ucodec_format_plane_count
ucodec_plugin_query
ucodec_plugin_rescan
ucodec_plugin_set_missing_cb
ucodec_probe
ucodec_probe_last_reason
ucodec_probe_nodes
ucodec_status_str
EOF
)

expected_egl=$(cat <<'EOF'
ucodec_egl_create_texture_from_dmabuf
ucodec_egl_destroy
EOF
)

actual_core=$(nm -D --defined-only --format=posix "$LIB" | awk '{print $1}' | sort)
actual_egl=$(nm -D --defined-only --format=posix "$EGL" | awk '{print $1}' | sort)

fail=0
if ! diff -u <(printf '%s\n' "$expected_core" | sort) <(printf '%s\n' "$actual_core"); then
    echo "FAIL: $LIB exports differ from the public ucodec_* surface" >&2
    fail=1
fi
if ! diff -u <(printf '%s\n' "$expected_egl" | sort) <(printf '%s\n' "$actual_egl"); then
    echo "FAIL: $EGL exports differ from the public ucodec_egl_* surface" >&2
    fail=1
fi
[[ "$fail" -eq 0 ]] || exit 1

echo "ABI exports OK: $(printf '%s\n' "$actual_core" | wc -l) core +" \
     "$(printf '%s\n' "$actual_egl" | wc -l) EGL symbols, no internals"
