#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E-4 decode + DMABUF + EGL: encode a reference IVF, decode via
# player_harness --dmabuf --egl. Verifies frame count, dmabuf descriptors
# (fourcc/modifier/planes), fd alive inside the callback, and a
# non-degenerate pixel from the EGL zero-copy import.
# DMABUF output is VAAPI-only in S3 -> SKIP (77) on other machines.
set -euo pipefail

ENC="${1:?usage: run_e2e_dmabuf.sh <encode_harness> <player_harness> <probe_cli>}"
PLY="${2:?usage: run_e2e_dmabuf.sh <encode_harness> <player_harness> <probe_cli>}"
PRB="${3:?usage: run_e2e_dmabuf.sh <encode_harness> <player_harness> <probe_cli>}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
OUT="$WORK/e2e4.ivf"

if ! "$PRB" 2>/dev/null | grep -q '"has_vaapi": 1'; then
    # UCODEC_REQUIRE_HW ("1"/"all", or a list containing "va") declares the
    # runner to have the device: a missing VAAPI is then a broken runner,
    # not an honest skip (TESTING.md "hardware gate").
    case ",${UCODEC_REQUIRE_HW:-0}," in
        ,1,*|,all,*|*,va,*)
            echo "FAIL: UCODEC_REQUIRE_HW requires va but no VAAPI here" \
                 "(dmabuf decode output is VAAPI-only)"
            exit 1
            ;;
    esac
    echo "SKIP: no VAAPI here (dmabuf decode output is VAAPI-only in S3)"
    exit 77
fi

"$ENC" -o "$OUT" -w 640 -h 360 -n 24 -f 24 -c h264

summary=$("$PLY" -i "$OUT" --dmabuf --egl --expect-frames 24 --expect-w 640 \
                    --expect-h 360 --expect-fmt nv12)
echo "$summary"

grep -q '"path":"vaapi"' <<<"$summary" \
    || { echo "FAIL: expected vaapi path"; exit 1; }
grep -q '"fd_valid":true' <<<"$summary" \
    || { echo "FAIL: fd not valid during callback"; exit 1; }
grep -q '"pts_monotonic":true' <<<"$summary" \
    || { echo "FAIL: PTS not monotonic"; exit 1; }
# EGL leg: absent = no GL context on this machine (headless); "fail" =
# import/sampling genuinely broken. The harness exit code already treats
# only the latter as failure.
if grep -q '"egl":"fail"' <<<"$summary"; then
    echo "FAIL: EGL zero-copy import did not sample content"; exit 1
fi
if grep -q '"egl":"ok"' <<<"$summary"; then
    echo "E2E-4 (dmabuf decode + EGL import) OK"
else
    echo "E2E-4 (dmabuf decode) OK [egl leg not run: no GL context]"
fi
