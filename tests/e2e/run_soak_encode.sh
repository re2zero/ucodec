#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-7 precursor (S5): encode-side long-run stability gate.
#
#   phase 1 continuous: one realtime-paced 1080p recorder session kept
#     wall-clock alive (--secs), MP4 output validated like E2E-6
#   phase 2 churn: in-process repeated create -> encode -> flush ->
#     destroy rounds (--churn-secs) - per-session leaks (hwframes pools,
#     driver handles, registry slots) show up here, not in phase 1
#
# Both phases are monitored externally: fd count + VmRSS sampled from
# /proc/<pid> every 2s. Gates (per phase):
#   fd:  max(last quarter) <= max(middle half) + 4
#   RSS: max(last quarter) <= max(middle half) + 48 MiB
#   phase exit code 0; continuous output decodable, exact frame count
# The middle-half baseline skips the warmup ramp (x264 thread pool init
# is hundreds of MB within the first seconds); the full >=10 min
# encode+decode loop is E2E-7 (S6, ra_harness).
#
# Duration: UCODEC_SOAK_SECS (default 60) is per-phase wall time.
set -euo pipefail

BIN="${1:?usage: run_soak_encode.sh <encode_harness>}"
SECS="${UCODEC_SOAK_SECS:-60}"
FPS=30
FD_TOL=4            # fds: per-session resources must return to baseline
RSS_TOL_KB=49152    # 48 MiB: absorbs allocator jitter, catches monotonic growth

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
OUT="$WORK/soak.mp4"

# Sample "fd_count rss_kb" lines while the phase process is alive. A reaped
# child has no /proc entry; a finished-but-unwaited one is state Z with an
# empty fd table - both terminate the loop. Every /proc read is ||-guarded:
# under `set -euo pipefail` an unguarded `fds=$(ls ... | wc -l)` whose ls
# fails (child exits between the State check and this read) silently kills
# the whole script (S6 caught this race in the RA sibling script).
monitor() {
    local pid="$1" log="$2" state fds rss
    while :; do
        state=$(awk '/^State/{print $2}' "/proc/$pid/status" 2>/dev/null) || break
        [[ -z "$state" || "$state" == "Z" ]] && break
        fds=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l) || break
        rss=$(awk '/^VmRSS/{print $2}' "/proc/$pid/status" 2>/dev/null) || break
        [[ -n "$fds" && -n "$rss" ]] || break
        echo "$fds ${rss:-0}" >> "$log"
        sleep 2
    done
}

run_phase() {
    local log="$1"; shift
    : > "$log"
    "$@" & local pid=$!
    monitor "$pid" "$log"
    wait "$pid" || { echo "FAIL: phase exited non-zero: $*"; exit 1; }
}

# Windows: baseline = max of the middle half, verdict = max of the last
# quarter. The middle-half baseline skips the warmup ramp (x264 threads,
# pools - several seconds and hundreds of MB) that would false-positive a
# short run; churn rounds oscillate freely within a window, only drift
# BETWEEN windows fails. Needs >= 8 samples (2s cadence: SECS >= ~20).
analyze() {
    local log="$1" label="$2" n b0 b1 v0 base_fds base_rss last_fds last_rss
    n=$(wc -l < "$log")
    if (( n < 8 )); then
        echo "FAIL: $label produced only $n samples - raise UCODEC_SOAK_SECS"
        exit 1
    fi
    b0=$(( n / 4 )); b1=$(( 3 * n / 4 )); v0=$(( 3 * n / 4 ))
    base_fds=$(sed -n "$((b0 + 1)),${b1}p" "$log" | awk '{ if ($1 > m) m = $1 } END { print m + 0 }')
    base_rss=$(sed -n "$((b0 + 1)),${b1}p" "$log" | awk '{ if ($2 > m) m = $2 } END { print m + 0 }')
    last_fds=$(sed -n "$((v0 + 1)),${n}p" "$log" | awk '{ if ($1 > m) m = $1 } END { print m + 0 }')
    last_rss=$(sed -n "$((v0 + 1)),${n}p" "$log" | awk '{ if ($2 > m) m = $2 } END { print m + 0 }')
    echo "soak $label: samples=$n fd base=$base_fds last=$last_fds " \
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

echo "soak: phase 1/2 continuous ${SECS}s 1080p@${FPS} (recorder fidelity)"
run_phase "$WORK/cont.log" "$BIN" -o "$OUT" -w 1920 -h 1080 -f "$FPS" \
    -c h264 --no-low-latency --secs "$SECS"
analyze "$WORK/cont.log" continuous

[[ -s "$OUT" ]] || { echo "FAIL: soak output empty"; exit 1; }
ffmpeg -v error -i "$OUT" -map 0:v:0 -f null - 2>/dev/null
expected=$(( SECS * FPS ))
read_frames=$(ffprobe -v error -select_streams v:0 -count_frames \
    -show_entries stream=nb_read_frames -of csv=p=0 "$OUT")
[[ "$read_frames" == "$expected" ]] \
    || { echo "FAIL: expected $expected frames, got $read_frames"; exit 1; }

echo "soak: phase 2/2 session churn ${SECS}s (leak hunting)"
run_phase "$WORK/churn.log" "$BIN" --churn-secs "$SECS" -w 1920 -h 1080 \
    -f "$FPS" -c h264 --no-low-latency
analyze "$WORK/churn.log" churn

echo "E2E-7 precursor (encode soak) OK: ${SECS}s x2 phases, fd/RSS flat"
