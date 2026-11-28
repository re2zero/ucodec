#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-2 encoder dmabuf input: two-pass zero-copy loopback driven by
# encode_harness --dmabuf (pass A RAM encode -> dmabuf decode export ->
# pass B encode_dmabuf). Machine-adaptive gate:
#   VAAPI+VCE   -> "ok":        second pass encodes, decoded by player_harness
#   VAAPI noVCE -> "unsupported":every frame refused UNSUPPORTED, nothing faked
#   no VAAPI    -> "not-run":    no dmabuf input exists; probe must agree
# "partial"/"ok-empty"/mixed outcomes fail everywhere - this gate exists
# to catch fake support, not to require hardware.
set -euo pipefail

ENC="${1:?usage: run_e2e_dmabuf_encode.sh <encode_harness> <probe_cli> <player_harness>}"
PRB="${2:?usage: run_e2e_dmabuf_encode.sh <encode_harness> <probe_cli> <player_harness>}"
PLY="${3:?usage: run_e2e_dmabuf_encode.sh <encode_harness> <probe_cli> <player_harness>}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
OUT="$WORK/e2e2.ivf"

summary="$("$ENC" --dmabuf -o "$OUT" -w 640 -h 360 -n 24 -f 24 -c h264)"
echo "$summary"

has_vaapi=0
"$PRB" 2>/dev/null | grep -q '"has_vaapi": 1' && has_vaapi=1

status=$(grep -o '"encode_dmabuf":"[a-z-]*"' <<<"$summary" | cut -d'"' -f4)
frames=$(grep -o '"dmabuf_frames":[0-9]*' <<<"$summary" | cut -d: -f2)
refusals=$(grep -o '"dmabuf_refusals":[0-9]*' <<<"$summary" | cut -d: -f2)
failures=$(grep -o '"failures":[0-9]*' <<<"$summary" | cut -d: -f2)
packets=$(grep -o '"encoded_packets":[0-9]*' <<<"$summary" | cut -d: -f2)

if [ "$status" = "ok" ]; then
    [ "$frames" -gt 0 ] || { echo "FAIL: ok with zero dmabuf frames"; exit 1; }
    [ "${failures:-0}" -eq 0 ] || { echo "FAIL: import failures on ok path"; exit 1; }
    [ "$packets" -gt 0 ] || { echo "FAIL: no second-pass packets"; exit 1; }
    "$PLY" -i "$OUT" --expect-frames 24 --expect-w 640 --expect-h 360 \
        > /dev/null \
        || { echo "FAIL: second-pass stream does not decode"; exit 1; }
    echo "E2E-2 (encode_dmabuf zero-copy loop) OK"
elif [ "$status" = "unsupported" ]; then
    # VCE-less VAAPI machine (e.g. r600): the refusal must be total.
    [ "$frames" -gt 0 ] || { echo "FAIL: unsupported verdict with no frames decoded"; exit 1; }
    [ "$refusals" = "$frames" ] || { echo "FAIL: refusal is not total"; exit 1; }
    [ "$packets" -eq 0 ] || { echo "FAIL: packets from a refused pass"; exit 1; }
    echo "E2E-2 (encode_dmabuf honest refusal on non-VCE machine) OK"
elif [ "$status" = "not-run" ]; then
    [ "$has_vaapi" -eq 0 ] || { echo "FAIL: not-run despite VAAPI probe"; exit 1; }
    echo "E2E-2 (dmabuf input not constructible without VAAPI) OK [skipped]"
else
    echo "FAIL: unexpected encode_dmabuf status: $status"
    exit 1
fi
