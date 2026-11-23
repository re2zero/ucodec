#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-6 recording scenario (S5): continuous 1080p encode -> IVF, the
# screen-recorder shape (encoding + container framing live in the
# harness). Recording-friendly settings: --no-low-latency.
# Acceptance: file non-zero, decodable by ucodec itself, codec/size,
# frame count exact.
#   leg 1: h264 300 frames @30fps (10 s)
#   leg 2: hevc 150 frames @30fps (5 s, capability confirmation)
set -euo pipefail

BIN="${1:?usage: run_e2e_record.sh <encode_harness> <player_harness>}"
PLY="${2:?usage: run_e2e_record.sh <encode_harness> <player_harness>}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

check_leg() {
    local out="$1" codec="$2" w="$3" h="$4" frames="$5"
    [[ -s "$out" ]] || { echo "FAIL: $codec output file empty"; exit 1; }

    local summary
    summary=$("$PLY" -i "$out" --expect-frames "$frames" \
        --expect-w "$w" --expect-h "$h")
    echo "$summary"
    grep -q "\"codec\":\"$codec\"" <<<"$summary" \
        || { echo "FAIL: codec not $codec"; exit 1; }
    grep -q "\"frames\":$frames" <<<"$summary" \
        || { echo "FAIL: $codec expected $frames frames"; exit 1; }
    echo "OK: $codec ${w}x${h} ${frames} frames"
}

# leg 1: h264 1080p 10 s continuous
OUT1="$WORK/record_h264.ivf"
"$BIN" -o "$OUT1" -w 1920 -h 1080 -n 300 -f 30 -c h264 --no-low-latency
check_leg "$OUT1" h264 1920 1080 300

# leg 2: hevc 1080p 5 s continuous
OUT2="$WORK/record_hevc.ivf"
"$BIN" -o "$OUT2" -w 1920 -h 1080 -n 150 -f 30 -c hevc --no-low-latency
check_leg "$OUT2" hevc 1920 1080 150

echo "E2E-6 (recording scenario) OK: h264 + hevc 1080p IVF"
