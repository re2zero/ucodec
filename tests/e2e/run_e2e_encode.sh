#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-1 encode loop (RAM): encode_harness -> MP4 -> ffprobe validation.
# The harness default is the low-latency shape; the no-low-latency ctest
# variant requests --no-low-latency via extra args (caller's choice, not
# hardcoded here - hardcoding made both variants the same shape).
# E2E-5 fallback: same script with E2E_FORCE_NO_HW=1 in the environment.
set -euo pipefail

BIN="${1:?usage: run_e2e_encode.sh <encode_harness> [extra harness args...]}"
shift || true
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
OUT="$WORK/e2e.mp4"

EXTRA=("$@")
if [[ "${E2E_FORCE_NO_HW:-0}" == "1" ]]; then
    export UCODEC_FORCE_NO_HW=1
    EXTRA+=(--sw)
fi

"$BIN" -o "$OUT" -w 640 -h 360 -n 60 -f 30 -c h264 "${EXTRA[@]}"
[[ -s "$OUT" ]] || { echo "FAIL: output file empty"; exit 1; }

# ffprobe validation: codec, size, decodability, duration
probe=$(ffprobe -v error -select_streams v:0 \
    -show_entries stream=codec_name,width,height,nb_frames \
    -show_entries format=duration -of csv=p=0 "$OUT")
echo "ffprobe: $probe"
grep -q "h264" <<<"$probe" || { echo "FAIL: codec not h264"; exit 1; }
grep -q "640" <<<"$probe" || { echo "FAIL: width not 640"; exit 1; }
grep -q "360" <<<"$probe" || { echo "FAIL: height not 360"; exit 1; }

# full decodability check: decode to null, count frames
frames=$(ffmpeg -v error -i "$OUT" -map 0:v:0 -f null - 2>&1 && \
    ffprobe -v error -select_streams v:0 -count_frames \
    -show_entries stream=nb_read_frames -of csv=p=0 "$OUT")
[[ "$frames" == "60" ]] || { echo "FAIL: expected 60 frames, got $frames"; exit 1; }

if [[ "${E2E_FORCE_NO_HW:-0}" == "1" ]]; then
    echo "E2E-5 (forced-no-hw) OK: encoded via software fallback"
else
    echo "E2E-1 (RAM encode loop) OK"
fi
