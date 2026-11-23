# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# Unit tests (CTest). The fallback runner is a scenario binary: one ctest
# entry per scenario because the probe result is cached per process.
# nvenc_roundtrip self-skips on machines/builds without NVENC; dmabuf and
# egl self-skip when the machine lacks the hardware pieces they need.

add_executable(uc-test-probe test_probe.cpp)
add_executable(uc-test-api test_api_boundary.cpp)
add_executable(uc-test-encoder-ram test_encoder_ram.cpp)
add_executable(uc-test-decoder-ram test_decoder_ram.cpp)
add_executable(uc-test-nvenc test_nvenc.cpp)
add_executable(uc-test-dmabuf test_dmabuf.cpp)
add_executable(uc-test-pkts test_pkts.cpp)
add_executable(uc-fallback-runner fallback_runner.cpp)
add_executable(uc-test-perf test_perf_encode.cpp)

# E1/E2 cross-validation: direct engines vs the FFEngine comparison
# adapters on the same driver (self-skips where a side is unavailable;
# sw_crossval runs on every machine with the SW direct engines built).
add_executable(uc-test-crossval test_crossval_nv.cpp test_crossval_sw.cpp)
target_link_libraries(uc-test-crossval PRIVATE
    ucodec GTest::gtest GTest::gtest_main)
target_include_directories(uc-test-crossval PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src
    ${FFMPEG_INCLUDE_DIRS})
target_compile_options(uc-test-crossval PRIVATE -Wno-unused-parameter)

# E5a: the VLD host layer gate (machine-independent parse/DPB tests +
# x264 corpus + staged conformance vectors) and the direct va decoder
# crossval (va slot vs ff-h264 software decode, pixel-exact).
add_executable(uc-test-va-host test_va_h264_host.cpp)
target_link_libraries(uc-test-va-host PRIVATE
    ucodec GTest::gtest GTest::gtest_main)
target_include_directories(uc-test-va-host PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_options(uc-test-va-host PRIVATE -Wno-unused-parameter)

add_executable(uc-test-va-direct test_va_direct.cpp)
target_link_libraries(uc-test-va-direct PRIVATE
    ucodec GTest::gtest GTest::gtest_main)
target_include_directories(uc-test-va-direct PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src
    ${FFMPEG_INCLUDE_DIRS})
target_compile_options(uc-test-va-direct PRIVATE -Wno-unused-parameter)

# E5b: the hevc VLD host layer gate (machine-independent parse/DPB
# tests + x265 corpus + staged conformance vectors).
add_executable(uc-test-va-hevc-host test_va_hevc_host.cpp)
target_link_libraries(uc-test-va-hevc-host PRIVATE
    ucodec GTest::gtest GTest::gtest_main)
target_include_directories(uc-test-va-hevc-host PRIVATE
    ${CMAKE_SOURCE_DIR}/src)
target_compile_options(uc-test-va-hevc-host PRIVATE -Wno-unused-parameter)

# E5c: the vp9 host layer gate (no-parameter-set family: inline
# uncompressed header + 8-slot refresh ring + framing).
add_executable(uc-test-va-vp9-host test_va_vp9_host.cpp)
target_link_libraries(uc-test-va-vp9-host PRIVATE
    ucodec GTest::gtest GTest::gtest_main)
target_include_directories(uc-test-va-vp9-host PRIVATE
    ${CMAKE_SOURCE_DIR}/src)
target_compile_options(uc-test-va-vp9-host PRIVATE -Wno-unused-parameter)

foreach(t uc-test-probe uc-test-api uc-test-encoder-ram uc-test-decoder-ram
         uc-test-nvenc uc-test-dmabuf uc-test-pkts uc-fallback-runner
         uc-test-perf)
    target_link_libraries(${t} PRIVATE ucodec GTest::gtest GTest::gtest_main)
    target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${t} PRIVATE -Wno-unused-parameter)
endforeach()

# Packet-format tests (B2) carry the E3 bsf crossval: the direct MP4 ->
# Annex-B converter must match the libavcodec bsf byte-for-byte, so
# this binary also links the bsf side and reads the src/ headers.
target_link_libraries(uc-test-pkts PRIVATE
    PkgConfig::FFMPEG_avcodec PkgConfig::FFMPEG_avutil)
target_include_directories(uc-test-pkts PRIVATE ${CMAKE_SOURCE_DIR}/src)

# Pixel-format mapping: full-range YUVJ* aliases must land on the planar
# layouts (the native h264 decoder emits them for yuvj420p streams).
add_executable(uc-test-format-map test_format_map.cpp)
target_link_libraries(uc-test-format-map PRIVATE
    ucodec GTest::gtest GTest::gtest_main
    PkgConfig::FFMPEG_avcodec PkgConfig::FFMPEG_avutil)
target_include_directories(uc-test-format-map PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src)
target_compile_options(uc-test-format-map PRIVATE -Wno-unused-parameter)

# Encoder dmabuf-input test drives the internal importer directly
# (VAAPI machines without VCE cannot produce a hw encoder session).
add_executable(uc-test-encdmabuf test_enc_dmabuf.cpp)
target_link_libraries(uc-test-encdmabuf PRIVATE
    ucodec GTest::gtest GTest::gtest_main
    PkgConfig::FFMPEG_avcodec PkgConfig::FFMPEG_avutil)
target_include_directories(uc-test-encdmabuf PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(uc-test-encdmabuf PRIVATE -Wno-unused-parameter)

# EGL import test: real dma-buf via GBM, offscreen GLES2 context.
pkg_check_modules(GBM QUIET IMPORTED_TARGET gbm)
if(GBM_FOUND)
    add_executable(uc-test-egl test_egl.cpp)
    target_link_libraries(uc-test-egl PRIVATE
        ucodec ucodec-egl GTest::gtest GTest::gtest_main
        ${EGL_LIBRARIES} ${GLES2_LIBRARIES} ${GBM_LIBRARIES})
    target_include_directories(uc-test-egl PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${EGL_INCLUDE_DIRS} ${GLES2_INCLUDE_DIRS}
        ${GBM_INCLUDE_DIRS} ${LIBDRM_INCLUDE_DIRS})
    target_link_directories(uc-test-egl PRIVATE
        ${EGL_LIBRARY_DIRS} ${GLES2_LIBRARY_DIRS} ${GBM_LIBRARY_DIRS})
    target_compile_options(uc-test-egl PRIVATE -Wno-unused-parameter)
else()
    message(STATUS "tests: gbm not found, uc-test-egl not built")
endif()

add_test(NAME probe COMMAND uc-test-probe)
add_test(NAME api_boundary COMMAND uc-test-api)
add_test(NAME encoder_ram COMMAND uc-test-encoder-ram)
add_test(NAME decoder_ram COMMAND uc-test-decoder-ram)
add_test(NAME nvenc_roundtrip COMMAND uc-test-nvenc)
add_test(NAME dmabuf_output COMMAND uc-test-dmabuf)
add_test(NAME enc_dmabuf_input COMMAND uc-test-encdmabuf)
add_test(NAME packet_formats COMMAND uc-test-pkts)
add_test(NAME format_map COMMAND uc-test-format-map)
add_test(NAME fallback_hw_ok COMMAND uc-fallback-runner ok)
add_test(NAME fallback_no_hw COMMAND uc-fallback-runner nohw)
add_test(NAME fallback_hw_fail COMMAND uc-fallback-runner hwfail)
add_test(NAME fallback_dmabuf_no_hw COMMAND uc-fallback-runner dmabuf-nohw)
add_test(NAME nvenc_crossval COMMAND uc-test-crossval
         --gtest_filter=NvencCrossval.*:CuvidCrossval.*)
add_test(NAME sw_crossval COMMAND uc-test-crossval
         --gtest_filter=Dav1dCrossval.*:VpxCrossval.*:X264Crossval.*:X265Crossval.*)
add_test(NAME va_h264_host COMMAND uc-test-va-host)
add_test(NAME va_hevc_host COMMAND uc-test-va-hevc-host)
add_test(NAME va_vp9_host COMMAND uc-test-va-vp9-host)
add_test(NAME va_direct_crossval COMMAND uc-test-va-direct)
add_test(NAME perf_encode_1080p COMMAND uc-test-perf)

set_tests_properties(
    probe api_boundary encoder_ram decoder_ram nvenc_roundtrip dmabuf_output
    enc_dmabuf_input packet_formats
    fallback_hw_ok fallback_no_hw fallback_hw_fail fallback_dmabuf_no_hw
    PROPERTIES LABELS "unit")
set_tests_properties(perf_encode_1080p PROPERTIES LABELS "unit;perf")
set_tests_properties(nvenc_roundtrip PROPERTIES LABELS "unit;nvenc")
set_tests_properties(nvenc_crossval PROPERTIES LABELS "unit;nvenc")
set_tests_properties(sw_crossval PROPERTIES LABELS "unit")
set_tests_properties(va_h264_host PROPERTIES LABELS "unit")
set_tests_properties(va_hevc_host PROPERTIES LABELS "unit")
set_tests_properties(va_vp9_host PROPERTIES LABELS "unit")
set_tests_properties(va_direct_crossval PROPERTIES LABELS "unit")
set_tests_properties(dmabuf_output PROPERTIES LABELS "unit;dmabuf")
set_tests_properties(enc_dmabuf_input PROPERTIES LABELS "unit;dmabuf")
if(TARGET uc-test-egl)
    add_test(NAME egl_import COMMAND uc-test-egl)
    set_tests_properties(egl_import PROPERTIES LABELS "unit;dmabuf")
endif()

# x264 single-thread baseline per the S1 gate
set_tests_properties(perf_encode_1080p PROPERTIES
    ENVIRONMENT "UCODEC_ENC_THREADS=1")

# ASan gate (S3): LSan must stay silent on ucodec's own allocations.
# Third-party teardown leaks are suppressed via tests/lsan-suppressions.txt.
if(UCODEC_ENABLE_ASAN)
    set(_lsan_env
        "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/../lsan-suppressions.txt")
    foreach(t IN ITEMS probe api_boundary encoder_ram decoder_ram
                     nvenc_roundtrip nvenc_crossval sw_crossval dmabuf_output
                     enc_dmabuf_input packet_formats fallback_hw_ok
                     fallback_no_hw fallback_hw_fail fallback_dmabuf_no_hw
                     va_h264_host va_direct_crossval va_hevc_host
                     va_vp9_host)
        set_tests_properties(${t} PROPERTIES ENVIRONMENT "${_lsan_env}")
    endforeach()
    set_tests_properties(perf_encode_1080p PROPERTIES ENVIRONMENT
        "UCODEC_ENC_THREADS=1;${_lsan_env}")
    if(TARGET uc-test-egl)
        set_tests_properties(egl_import PROPERTIES ENVIRONMENT "${_lsan_env}")
    endif()
endif()
