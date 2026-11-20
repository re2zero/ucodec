#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-6 recording scenario (S5): continuous 1080p encode -> MP4, the
# deepin screen-recorder shape (DESIGN §1: 编码 MP4 H.264/HEVC, 封装在
# harness). Recording-friendly settings: --no-low-latency.
# Acceptance: file non-zero, playable (decode to null), codec/size,
# frame count exact, duration matches frames/fps.
#   leg 1: h264 300 frames @30fps (10 s)
#   leg 2: hevc 150 frames @30fps (5 s, capability confirmation)
set -euo pipefail

BIN="${1:?usage: run_e2e_record.sh <encode_harness>}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

check_leg() {
    local out="$1" codec="$2" w="$3" h="$4" frames="$5" fps="$6"
    [[ -s "$out" ]] || { echo "FAIL: $codec output file empty"; exit 1; }

    local stream_probe dur
    stream_probe=$(ffprobe -v error -select_streams v:0 \
        -show_entries stream=codec_name,width,height -of csv=p=0 "$out")
    dur=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$out")
    echo "ffprobe: $stream_probe duration=${dur}s"
    grep -q "$codec" <<<"$stream_probe" || { echo "FAIL: codec not $codec"; exit 1; }
    grep -q ",$w,$h" <<<"$stream_probe" || { echo "FAIL: size not ${w}x${h}"; exit 1; }

    # playability: full decode must not error
    ffmpeg -v error -i "$out" -map 0:v:0 -f null - 2>/dev/null

    local read_frames
    read_frames=$(ffprobe -v error -select_streams v:0 -count_frames \
        -show_entries stream=nb_read_frames -of csv=p=0 "$out")
    [[ "$read_frames" == "$frames" ]] \
        || { echo "FAIL: $codec expected $frames frames, got $read_frames"; exit 1; }

    # duration matches frames/fps (±0.25 s container rounding)
    local expected
    expected=$(awk -v f="$frames" -v r="$fps" 'BEGIN { printf "%.3f", f / r }')
    awk -v e="$expected" -v d="$dur" 'BEGIN {
        if (d < e - 0.25 || d > e + 0.25) { print "FAIL: duration " d "s, expected " e "s"; exit 1 }
    }' || exit 1
    echo "OK: $codec ${w}x${h} ${frames} frames, duration ${expected}s"
}

# leg 1: h264 1080p 10 s continuous
OUT1="$WORK/record_h264.mp4"
"$BIN" -o "$OUT1" -w 1920 -h 1080 -n 300 -f 30 -c h264 --no-low-latency
check_leg "$OUT1" h264 1920 1080 300 30

# leg 2: hevc 1080p 5 s continuous
OUT2="$WORK/record_hevc.mp4"
"$BIN" -o "$OUT2" -w 1920 -h 1080 -n 150 -f 30 -c hevc --no-low-latency
check_leg "$OUT2" hevc 1920 1080 150 30

echo "E2E-6 (recording scenario) OK: h264 + hevc 1080p MP4"
