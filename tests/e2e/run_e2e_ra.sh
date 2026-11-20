#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-7 functional legs (S6): ra_harness closed loop - controlled end
# encode -> simulated link (loss/delay/jitter) -> control end decode.
# Long-run stability is run_soak_ra.sh (E2E-7 proper); this one proves the
# loop's integrity gates in seconds:
#   leg 1: h264 1080p with 5% packet loss + 100ms delay + 20ms jitter -
#          decodes ride out the damage; the final GOP (loss-guarded) must
#          decode exactly (count/monotonic/last pts), >=90% overall.
#          5% over ~480 losable packets (600 frames minus the tail guard)
#          makes "zero drops" a ~1e-10 event: a PASS can never hide a
#          broken injector, and the 90% count gate keeps ~25x margin
#   leg 2: hevc clean stream + delay only (RA codec capability, no loss:
#          hevc concealment is not the leg under test)
#   leg 3: --dmabuf --egl control end (machine-adaptive: VAAPI machines
#          do the dmabuf + EGL render loop; others report an honest
#          not-run and run RAM; headless EGL reports no-display)
#   leg 4: --dmabuf-in controlled end (capture sim feeds encode_dmabuf;
#          machine-adaptive ok / unsupported / not-run, E2E-2 family)
# The harness gates itself (exit code); this script adds the loss sanity
# cross-check so a "PASS with zero link drops" cannot hide a broken
# loss injector.
set -euo pipefail

BIN="${1:?usage: run_e2e_ra.sh <ra_harness>}"

run_leg() {
    local label="$1"; shift
    local out rc=0
    out=$("$@" 2>/dev/null) || rc=$?
    echo "$out"
    [[ $rc -eq 0 ]] || { echo "FAIL: $label exited $rc"; exit 1; }
    echo "$out" | grep -q '"tail_frames":60\|"tail_frames":120' \
        || { echo "FAIL: $label clean-tail window missing"; exit 1; }
    echo "OK: $label"
}

echo "== E2E-7 leg 1: h264 1080p, loss 5%, delay 100ms, jitter 20ms"
out=$(run_leg ra-h264-loss "$BIN" -w 1920 -h 1080 -n 600 \
    --loss 0.05 --delay-ms 100 --jitter-ms 20)
# the loss injector must actually have bitten (>=3 drops over ~480)
drops=$(grep -o '"link_drops":[0-9]*' <<<"$out" | cut -d: -f2)
[[ "$drops" -ge 3 ]] \
    || { echo "$out"; echo "FAIL: loss injector produced only $drops drops"; exit 1; }
decoded=$(grep -o '"decoded":[0-9]*' <<<"$out" | cut -d: -f2)
[[ "$decoded" -ge 540 ]] \
    || { echo "$out"; echo "FAIL: decoded $decoded < 90% of 600"; exit 1; }
echo "$out"

echo "== E2E-7 leg 2: hevc 1080p clean + delay"
run_leg ra-hevc-delay "$BIN" -w 1920 -h 1080 -n 240 -c hevc --delay-ms 60

echo "== E2E-7 leg 3: control end --dmabuf --egl (machine-adaptive)"
run_leg ra-dmabuf-egl "$BIN" --dmabuf --egl -w 640 -h 360 -n 120 --delay-ms 40

echo "== E2E-7 leg 4: controlled end --dmabuf-in (machine-adaptive)"
out=$("$BIN" --dmabuf-in -w 640 -h 360 -n 90 --delay-ms 40 2>/dev/null) || {
    echo "$out"; echo "FAIL: ra-dmabuf-in exited non-zero"; exit 1; }
echo "$out"
shape=$(grep -o '"dmabuf_in":"[^"]*"' <<<"$out" | cut -d'"' -f4)
[[ "$shape" == "ok" || "$shape" == "unsupported" || "$shape" == "not-run" ]] \
    || { echo "FAIL: dmabuf_in shape '$shape' (partial/no-frames is a lie)"; exit 1; }

echo "E2E-7 functional (ra closed loop) OK"
