#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-1 encode loop (RAM): encode_harness -> IVF -> player_harness
# validation (frame count / geometry / decodability). No external media
# tools: the player is ucodec's own decoder loop.
# E2E-5 fallback: same script with E2E_FORCE_NO_HW=1 in the environment.
set -euo pipefail

BIN="${1:?usage: run_e2e_encode.sh <encode_harness> <player_harness> [extra harness args...]}"
PLY="${2:?usage: run_e2e_encode.sh <encode_harness> <player_harness> [extra harness args...]}"
shift 2
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
OUT="$WORK/e2e.ivf"

EXTRA=("$@")
if [[ "${E2E_FORCE_NO_HW:-0}" == "1" ]]; then
    export UCODEC_FORCE_NO_HW=1
    EXTRA+=(--sw)
fi

"$BIN" -o "$OUT" -w 640 -h 360 -n 60 -f 30 -c h264 "${EXTRA[@]}"
[[ -s "$OUT" ]] || { echo "FAIL: output file empty"; exit 1; }

summary=$("$PLY" -i "$OUT" --expect-frames 60 --expect-w 640 --expect-h 360 \
    ${E2E_FORCE_NO_HW:+--sw})
echo "$summary"
grep -q '"frames":60' <<<"$summary" \
    || { echo "FAIL: expected 60 decoded frames"; exit 1; }

if [[ "${E2E_FORCE_NO_HW:-0}" == "1" ]]; then
    grep -q '"path":"sw"' <<<"$summary" \
        || { echo "FAIL: expected sw path under forced-no-hw"; exit 1; }
    echo "E2E-5 (forced-no-hw) OK: encoded via software fallback"
else
    echo "E2E-1 (RAM encode loop) OK"
fi
