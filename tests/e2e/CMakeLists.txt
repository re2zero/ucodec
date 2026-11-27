# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# E2E tests: bash drivers around the example harnesses (no external tools).
# E2E-2 (encoder dmabuf input) landed in S4: machine-adaptive, every
# machine has an honest PASS shape (zero-copy loop / total refusal /
# no-input-by-probe-agreement).

set(E2E_SCRIPTS_DIR ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME e2e_encode_ram
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_encode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>)
add_test(NAME e2e_encode_ram_no_low_latency
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_encode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness> --no-low-latency)
add_test(NAME e2e_decode_ram
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_decode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>)
add_test(NAME e2e_fallback_no_hw_encode
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_encode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>)
add_test(NAME e2e_fallback_no_hw_decode
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_decode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>)
add_test(NAME e2e_decode_dmabuf_egl
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_dmabuf.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>
        $<TARGET_FILE:ucodec-probe>)
add_test(NAME e2e_encode_dmabuf
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_dmabuf_encode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-probe>
        $<TARGET_FILE:ucodec-player-harness>)
# E2E-6 recording scenario (S5): continuous 1080p h264+hevc -> MP4.
add_test(NAME e2e_record_1080p
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_record.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>)
# E2E-7 precursor (S5): encode-side soak, fd/RSS drift gates. Wall time is
# 2 x UCODEC_SOAK_SECS (default 60s per phase); the RA closed-loop soak is
# soak_ra below (S6).
add_test(NAME soak_encode
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_soak_encode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>)
# AV1 software encode soak (companion of the SVT retention gate): same driver, smaller
# frames and a shorter window (30 s) so ctest stays cheap; the 2 s
# sampling cadence still yields 15 samples. Continuous phase only: the
# churn phase would gate libSVT's per-handle pool + allocator caching
# (see the script header); per-submit retention is gated tightly by
# EncoderRam.Av1InputRetentionBounded.
add_test(NAME soak_encode_av1
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_soak_encode.sh
        $<TARGET_FILE:ucodec-encode-harness>
        $<TARGET_FILE:ucodec-player-harness>)
# E2E-7 functional legs (S6): RA closed loop, loss/delay injection,
# machine-adaptive dmabuf/EGL shapes.
add_test(NAME e2e_ra
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_ra.sh
        $<TARGET_FILE:ucodec-ra-harness>)
# E2E-7 (S6): RA closed-loop soak, double-gated (in-process /proc/self
# assertions + this script's external sampling, identical windows).
# Wall time is 2 x UCODEC_RA_SECS (default 60s per phase); evidence runs
# use 600 (>=10 min per phase).
add_test(NAME soak_ra
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_soak_ra.sh
        $<TARGET_FILE:ucodec-ra-harness>)
# Dev-package closed loop (S7): stage-install + find_package(ucodec)
# consumer build. Takes the binary dir (cmake --install source), not a
# target file.
add_test(NAME e2e_dev_config
    COMMAND bash ${E2E_SCRIPTS_DIR}/run_e2e_dev_config.sh
        ${CMAKE_BINARY_DIR})

set_tests_properties(e2e_encode_ram e2e_encode_ram_no_low_latency e2e_decode_ram
    PROPERTIES LABELS "e2e")
set_tests_properties(e2e_fallback_no_hw_encode e2e_fallback_no_hw_decode
    PROPERTIES LABELS "e2e" ENVIRONMENT "E2E_FORCE_NO_HW=1")
# 77 = SKIP: VAAPI-only path on a machine without VAAPI
set_tests_properties(e2e_decode_dmabuf_egl
    PROPERTIES LABELS "e2e;dmabuf" SKIP_RETURN_CODE 77)
# E2E-2 passes on every machine: the honest shape differs (ok/refusal/
# not-run), faking support is the only failure mode.
set_tests_properties(e2e_encode_dmabuf PROPERTIES LABELS "e2e;dmabuf")
set_tests_properties(e2e_record_1080p PROPERTIES LABELS "e2e")
set_tests_properties(e2e_ra PROPERTIES LABELS "e2e")
set_tests_properties(e2e_dev_config PROPERTIES LABELS "e2e")
# ASan slows encoding below realtime on weak machines, stretching the
# paced phase; the timeout covers 2 phases at ~3x stretch plus decode.
set_tests_properties(soak_encode PROPERTIES LABELS "e2e;soak" TIMEOUT 900)
set_tests_properties(soak_encode_av1 PROPERTIES
    LABELS "e2e;soak"
    ENVIRONMENT "UCODEC_SOAK_CODEC=av1;UCODEC_SOAK_W=640;UCODEC_SOAK_H=360;UCODEC_SOAK_SECS=30;UCODEC_SOAK_SKIP_CHURN=1"
    TIMEOUT 900)
set_tests_properties(soak_ra PROPERTIES LABELS "e2e;soak" TIMEOUT 900)

# GPU serialization (same lock as the unit suite): every driver below opens
# encoder/decoder sessions - hardware when the machine has it - and the
# soak legs need a stable device for their whole window. `ctest -jN` must
# not interleave them; a serial failure is a real failure.
set_tests_properties(
    e2e_encode_ram e2e_encode_ram_no_low_latency e2e_decode_ram
    e2e_fallback_no_hw_encode e2e_fallback_no_hw_decode
    e2e_decode_dmabuf_egl e2e_encode_dmabuf e2e_record_1080p
    soak_encode soak_encode_av1 e2e_ra soak_ra
    PROPERTIES RESOURCE_LOCK gpu)

if(UCODEC_ENABLE_ASAN)
    set(_lsan_env
        "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/../lsan-suppressions.txt")
    set_tests_properties(e2e_encode_ram e2e_encode_ram_no_low_latency
        e2e_decode_ram e2e_decode_dmabuf_egl e2e_encode_dmabuf
        e2e_record_1080p soak_encode e2e_ra soak_ra
        PROPERTIES ENVIRONMENT "${_lsan_env}")
    # The AV1 soak keeps its codec/size selector and adds the suppressions.
    # Its RSS window is skipped under ASan: the quarantine holds freed SVT
    # pool chunks, so the envelope grows for sanitizer reasons (release
    # builds plateau at ~418 MB; see TESTING 4.3). LSan still reports real
    # leaks at exit and the fd/lifecycle gates stay active.
    set_tests_properties(soak_encode_av1 PROPERTIES ENVIRONMENT
        "UCODEC_SOAK_CODEC=av1;UCODEC_SOAK_W=640;UCODEC_SOAK_H=360;UCODEC_SOAK_SECS=30;UCODEC_SOAK_SKIP_CHURN=1;UCODEC_SOAK_RSS_GATE=0;${_lsan_env}")
    # The dev-config consumer links the staged (ASan) .so and needs the
    # same suppressions; the script itself adds matching C/LD flags.
    set_tests_properties(e2e_dev_config
        PROPERTIES ENVIRONMENT "${_lsan_env}")
    set_tests_properties(e2e_fallback_no_hw_encode e2e_fallback_no_hw_decode
        PROPERTIES ENVIRONMENT "E2E_FORCE_NO_HW=1;${_lsan_env}")
else()
    set_tests_properties(e2e_fallback_no_hw_encode e2e_fallback_no_hw_decode
        PROPERTIES ENVIRONMENT "E2E_FORCE_NO_HW=1")
endif()
