#!/usr/bin/env bash
# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-7 precursor (S5): encode-side long-run stability gate.
#
#   phase 1 continuous: one realtime-paced 1080p recorder session kept
#     wall-clock alive (--secs), IVF output validated like E2E-6
#   phase 2 churn: in-process repeated create -> encode -> flush ->
#     destroy rounds (--churn-secs) - per-session leaks (hwframes pools,
#     driver handles, registry slots) show up here, not in phase 1
#
# Both phases are monitored externally: fd count + VmRSS sampled from
# /proc/<pid> (2 s cadence; churn uses 0.2 s, see MON_SLEEP). Gates (per phase):
#   fd:  max(last quarter) <= max(middle half) + 4
#   RSS: max(last quarter) <= max(middle half) + 48 MiB
#   phase exit code 0; continuous output decodable, exact frame count
# The middle-half baseline skips the warmup ramp (x264 thread pool init
# is hundreds of MB within the first seconds); the full >=10 min
# encode+decode loop is E2E-7 (S6, ra_harness).
#
# Duration: UCODEC_SOAK_SECS (default 60) is per-phase wall time.
# Codec/size: UCODEC_SOAK_CODEC (h264 default; av1 exercises the SVT-AV1
# software engine) and UCODEC_SOAK_W/UCODEC_SOAK_H (1920x1080 default).
# Phases: UCODEC_SOAK_SKIP_CHURN=1 runs only the continuous phase - used by
# the AV1 variant because libSVT preallocates its picture pool per handle
# (hundreds of MB at the RA preset) and the C allocator retains freed
# pools, so a session-churn RSS window would gate allocator caching rather
# than engine leaks; SVT per-frame retention is gated by
# EncoderRam.Av1InputRetentionBounded.
set -euo pipefail

BIN="${1:?usage: run_soak_encode.sh <encode_harness> <player_harness>}"
PLY="${2:?usage: run_soak_encode.sh <encode_harness> <player_harness>}"
SECS="${UCODEC_SOAK_SECS:-60}"
CODEC="${UCODEC_SOAK_CODEC:-h264}"
WIDTH="${UCODEC_SOAK_W:-1920}"
HEIGHT="${UCODEC_SOAK_H:-1080}"
SKIP_CHURN="${UCODEC_SOAK_SKIP_CHURN:-0}"
# ASan builds keep the fd/lifecycle gates but skip the RSS window: the
# sanitizer quarantine holds freed chunks and grows the RSS envelope
# independently of the engine (release builds plateau; see TESTING 4.3).
RSS_GATE="${UCODEC_SOAK_RSS_GATE:-1}"
FPS=30
FD_TOL=4            # fds: per-session resources must return to baseline
RSS_TOL_KB=49152    # 48 MiB: absorbs allocator jitter, catches monotonic growth
# External /proc sampling cadence. Churn densifies it: an NVENC round on a
# fast host (RTX 5090) can finish in ~0.23 s and per-session fds/RSS swing
# (19..43 fds) within a round; 2 s aliases the phase and the max-window
# gate compares different phases instead of the round-invariant level.
MON_SLEEP=2

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
OUT="$WORK/soak.ivf"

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
        sleep "${MON_SLEEP:-2}"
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
    if [[ "$RSS_GATE" == "1" ]]; then
        if (( last_rss > base_rss + RSS_TOL_KB )); then
            echo "FAIL: $label rss drift $((last_rss - base_rss))kB > ${RSS_TOL_KB}kB"
            exit 1
        fi
    else
        echo "soak $label: rss window skipped (UCODEC_SOAK_RSS_GATE=0)"
    fi
}

echo "soak: phase 1/2 continuous ${SECS}s ${WIDTH}x${HEIGHT}@${FPS} " \
     "${CODEC} (recorder fidelity)"
run_phase "$WORK/cont.log" "$BIN" -o "$OUT" -w "$WIDTH" -h "$HEIGHT" -f "$FPS" \
    -c "$CODEC" --no-low-latency --secs "$SECS"
analyze "$WORK/cont.log" continuous

[[ -s "$OUT" ]] || { echo "FAIL: soak output empty"; exit 1; }
expected=$(( SECS * FPS ))
"$PLY" -i "$OUT" --expect-frames "$expected" --expect-w "$WIDTH" \
    --expect-h "$HEIGHT" > /dev/null \
    || { echo "FAIL: soak output decode/count gate failed"; exit 1; }

echo "soak: phase 2/2 session churn ${SECS}s (leak hunting)"
if [[ "$SKIP_CHURN" == "1" ]]; then
    echo "soak: churn phase skipped (UCODEC_SOAK_SKIP_CHURN=1)"
else
    MON_SLEEP=0.2
    run_phase "$WORK/churn.log" "$BIN" --churn-secs "$SECS" -w "$WIDTH" -h "$HEIGHT" \
        -f "$FPS" -c "$CODEC" --no-low-latency
    analyze "$WORK/churn.log" churn
fi

if [[ "$SKIP_CHURN" == "1" ]]; then
    echo "E2E-7 precursor (encode soak, ${CODEC}) OK: ${SECS}s continuous, " \
         "fd/RSS flat"
else
    echo "E2E-7 precursor (encode soak, ${CODEC}) OK: ${SECS}s x2 phases, " \
         "fd/RSS flat"
fi
