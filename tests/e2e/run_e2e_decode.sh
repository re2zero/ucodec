#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-3 decode loop (RAM): encode a reference IVF, decode via
# player_harness, verify frame count / format / PTS monotonicity.
# E2E-5 fallback variant: E2E_FORCE_NO_HW=1.
set -euo pipefail

ENC="${1:?usage: run_e2e_decode.sh <encode_harness> <player_harness>}"
PLY="${2:?usage: run_e2e_decode.sh <encode_harness> <player_harness>}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
OUT="$WORK/e2e.ivf"

if [[ "${E2E_FORCE_NO_HW:-0}" == "1" ]]; then
    export UCODEC_FORCE_NO_HW=1
fi

"$ENC" -o "$OUT" -w 640 -h 360 -n 48 -f 24 -c h264 --no-low-latency ${E2E_FORCE_NO_HW:+--sw}

# player_harness exits non-zero on expectation mismatch and prints JSON
summary=$("$PLY" -i "$OUT" --expect-frames 48 --expect-w 640 --expect-h 360)
echo "$summary"
grep -q '"pts_monotonic":true' <<<"$summary" \
    || { echo "FAIL: PTS not monotonic"; exit 1; }

if [[ "${E2E_FORCE_NO_HW:-0}" == "1" ]]; then
    grep -q '"path":"sw"' <<<"$summary" \
        || { echo "FAIL: expected sw path under forced-no-hw"; exit 1; }
    echo "E2E-5 (decode fallback) OK"
else
    echo "E2E-3 (RAM decode loop) OK"
fi
