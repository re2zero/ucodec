#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-7 (S6): remote-assistance closed-loop long-run stability.
#
#   phase 1 continuous: realtime-paced 1080p RA loop (--secs): one encoder
#     + one decoder session kept wall-clock alive, mild loss/delay on the
#     link (realistic damage, not a sterile stream)
#   phase 2 churn: in-process repeated full RA rounds (create -> 12
#     frames through the link -> flush -> destroy, both ends) until the
#     deadline - per-session leaks (hwframes pools, VA contexts,
#     EGLImages, registry slots) show up here
#
# Both phases pass --dmabuf --egl: VAAPI machines run the full
# decode-to-dmabuf + EGL render loop (the S6 evidence surface: long-run
# fd semantics of VAAPI dmabuf export + per-frame EGL import); machines
# without VAAPI report an honest not-run and soak the RAM loop.
#
# Double gate (the E2E-7 form, DESIGN §3.9): the harness samples its own
# /proc/self (fd + VmRSS) in-process and asserts S5 window semantics
# (middle-half baseline vs last-quarter verdict, fd +4 / RSS +48MiB) -
# its exit code is gate #1; this script samples the same process from
# outside with identical windows and thresholds - gate #2, mutual
# corroboration of the two views.
#
# Duration: UCODEC_RA_SECS (default 60) is per-phase wall time; evidence
# runs use 600 (>=10 min per phase, the E2E-7 bar).
set -euo pipefail

BIN="${1:?usage: run_soak_ra.sh <ra_harness>}"
SECS="${UCODEC_RA_SECS:-60}"
FPS=30
FD_TOL=4
RSS_TOL_KB=49152    # 48 MiB
# External /proc sampling cadence. Churn densifies it: a round on a fast
# host (RTX 5090) can finish in ~0.36 s and the driver's per-session fds
# swing 17..64 inside a round; 2 s aliases the phase and the max-window
# gate sees noise instead of the round-invariant level.
MON_SLEEP=2

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# Sample "fd_count rss_kb" lines while the phase process is alive (same
# helper as run_soak_encode.sh: reaped child = no entry, finished but
# unwaited = state Z with an empty fd table - both end the loop).
# Every /proc read is ||-guarded: under `set -euo pipefail` an unguarded
# `fds=$(ls ... | wc -l)` whose ls fails (child exits between the State
# check and this read) would silently kill the whole script (pipefail
# propagates ls's status 2 through set -e) - cost us one 10-min evidence
# run before the race was found.
monitor() {
    local pid="$1" log="$2" state fds rss
    while :; do
        state=$(awk '/^State/{print $2}' "/proc/$pid/status" 2>/dev/null) || break
        [[ -z "$state" || "$state" == "Z" ]] && break
        fds=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l) || break
        rss=$(awk '/^VmRSS/{print $2}' "/proc/$pid/status" 2>/dev/null) || break
        [[ -n "$fds" && -n "$rss" ]] || break
        echo "$fds ${rss:-0}" >> "$log"
        sleep "${MON_SLEEP:-2}"
    done
}

run_phase() {
    local log="$1" json="$2"; shift 2
    : > "$log"
    "$@" > "$json" 2>/dev/null & local pid=$!
    monitor "$pid" "$log"
    if ! wait "$pid"; then
        cat "$json" || true
        echo "FAIL: phase exited non-zero (internal gates): $*"
        exit 1
    fi
    cat "$json"
}

# Windows: baseline = max of the middle half, verdict = max of the last
# quarter (skips the x264 warmup ramp; needs >= 8 samples => SECS >= 20).
analyze() {
    local log="$1" label="$2" n b0 b1 v0 base_fds base_rss last_fds last_rss
    n=$(wc -l < "$log")
    if (( n < 8 )); then
        echo "FAIL: $label produced only $n samples - raise UCODEC_RA_SECS"
        exit 1
    fi
    b0=$(( n / 4 )); b1=$(( 3 * n / 4 )); v0=$(( 3 * n / 4 ))
    base_fds=$(sed -n "$((b0 + 1)),${b1}p" "$log" | awk '{ if ($1 > m) m = $1 } END { print m + 0 }')
    base_rss=$(sed -n "$((b0 + 1)),${b1}p" "$log" | awk '{ if ($2 > m) m = $2 } END { print m + 0 }')
    last_fds=$(sed -n "$((v0 + 1)),${n}p" "$log" | awk '{ if ($1 > m) m = $1 } END { print m + 0 }')
    last_rss=$(sed -n "$((v0 + 1)),${n}p" "$log" | awk '{ if ($2 > m) m = $2 } END { print m + 0 }')
    echo "soak-ra $label: samples=$n fd base=$base_fds last=$last_fds " \
         "rss base=${base_rss}kB last=${last_rss}kB"
    if (( last_fds > base_fds + FD_TOL )); then
        echo "FAIL: $label fd drift $((last_fds - base_fds)) > $FD_TOL"
        exit 1
    fi
    if (( last_rss > base_rss + RSS_TOL_KB )); then
        echo "FAIL: $label rss drift $((last_rss - base_rss))kB > ${RSS_TOL_KB}kB"
        exit 1
    fi
}

# Gate #1 evidence: the in-process monitor verdict must be "ok".
internal_ok() {
    local json="$1" label="$2" mon
    mon=$(grep -o '"monitor":"[^"]*"' "$json" | head -1 | cut -d'"' -f4)
    [[ "$mon" == "ok" ]] \
        || { echo "FAIL: $label in-process monitor verdict: '$mon'"; exit 1; }
    echo "soak-ra $label: in-process monitor ok (gate #1)"
}

echo "E2E-7 phase 1/2: RA closed loop ${SECS}s 1080p@${FPS} (dmabuf+egl when available)"
run_phase "$WORK/cont.log" "$WORK/cont.json" "$BIN" --secs "$SECS" \
    --loss 0.001 --delay-ms 50 --dmabuf --egl -w 1920 -h 1080 -f "$FPS"
internal_ok "$WORK/cont.json" continuous
analyze "$WORK/cont.log" continuous

echo "E2E-7 phase 2/2: RA round churn ${SECS}s (leak hunting, both ends)"
MON_SLEEP=0.2
run_phase "$WORK/churn.log" "$WORK/churn.json" "$BIN" --churn-secs "$SECS" \
    --dmabuf --egl -w 1920 -h 1080 -f "$FPS"
internal_ok "$WORK/churn.json" churn
analyze "$WORK/churn.log" churn

echo "E2E-7 (RA closed-loop soak) OK: ${SECS}s x2 phases, fd/RSS flat (double-gated)"
