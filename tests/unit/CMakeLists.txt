# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# Unit tests (CTest). The fallback runner is a scenario binary: one ctest
# entry per scenario because the probe result is cached per process.
# nvenc_roundtrip self-skips on machines/builds without NVENC; dmabuf and
# egl self-skip when the machine lacks the hardware pieces they need.
#
# P2-1: tests link ucodec_internal (the static archive built from the same
# objects) because several of them drive host-layer classes directly on
# purpose. libucodec.so exports only the public C surface, so the shared
# library is exercised by the e2e harnesses and the dev-config consumer
# instead.
#
# P0-4: x264/x265 live in the separate GPL plugin. Test binaries link the
# static archive, so dladdr() sees the test executable, not libucodec.so;
# point the loader at the plugin build directory explicitly. Corpus
# generation still uses the x264/x265 APIs directly (dev-only binaries,
# never installed).
if(NOT TARGET ucodec_26x)
    message(FATAL_ERROR
        "ucodec tests require the GPL companion plugin "
        "(libx264/libx265 dev files + UCODEC_BUILD_26X_PLUGIN=ON). "
        "Configure with UCODEC_BUILD_TESTS=OFF to build the LGPL core "
        "without x264/x265.")
endif()
set(_uc_plugin_env "UCODEC_PLUGIN_PATH=$<TARGET_FILE_DIR:ucodec_26x>")

add_executable(uc-test-probe test_probe.cpp)
add_executable(uc-test-api test_api_boundary.cpp)
add_executable(uc-test-encoder-ram test_encoder_ram.cpp)
add_executable(uc-test-decoder-ram test_decoder_ram.cpp)
add_executable(uc-test-color-info test_color_info.cpp)
add_executable(uc-test-nvenc test_nvenc.cpp)
add_executable(uc-test-node-select test_node_select.cpp)
# P1-5e reads the encoded HEVC SPS (profile/bit depth) with the host
# parser, same as the va host tests.
target_include_directories(uc-test-nvenc PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_executable(uc-test-dmabuf test_dmabuf.cpp)
add_executable(uc-test-pkts test_pkts.cpp)
add_executable(uc-fallback-runner fallback_runner.cpp)
add_executable(uc-test-perf test_perf_encode.cpp)

# E5a: the VLD host layer gate (machine-independent parse/DPB tests +
# x264 corpus + staged conformance vectors) and the direct va decoder
# crossval (va slot vs openh264 / de265 / vpx-vp9 software decode,
# pixel-exact).
set(UCODEC_TEST_CORPUS_INCLUDES
    ${X264_INCLUDE_DIR} ${X265_INCLUDE_DIR} ${VPX_INCLUDE_DIR})
set(UCODEC_TEST_CORPUS_LIBS
    ${X264_LIBRARY} ${X265_LIBRARY} ${VPX_LIBRARY})

# NVDEC cross-validation: direct cuvid vs the direct software reference
# (de265 / vpx-vp9), same corpus; self-skips without NVENC hardware.
add_executable(uc-test-crossval-nv test_crossval_nv.cpp)
target_link_libraries(uc-test-crossval-nv PRIVATE
    ucodec_internal GTest::gtest GTest::gtest_main ${UCODEC_TEST_CORPUS_LIBS})
target_include_directories(uc-test-crossval-nv PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src
    ${UCODEC_TEST_CORPUS_INCLUDES})
target_compile_options(uc-test-crossval-nv PRIVATE -Wno-unused-parameter)

add_executable(uc-test-va-host test_va_h264_host.cpp)
target_link_libraries(uc-test-va-host PRIVATE
    ucodec_internal GTest::gtest GTest::gtest_main ${UCODEC_TEST_CORPUS_LIBS})
target_include_directories(uc-test-va-host PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}
    ${UCODEC_TEST_CORPUS_INCLUDES})
target_compile_options(uc-test-va-host PRIVATE -Wno-unused-parameter)

add_executable(uc-test-va-direct test_va_direct.cpp)
target_link_libraries(uc-test-va-direct PRIVATE
    ucodec_internal GTest::gtest GTest::gtest_main ${UCODEC_TEST_CORPUS_LIBS})
target_include_directories(uc-test-va-direct PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src
    ${UCODEC_TEST_CORPUS_INCLUDES})
target_compile_options(uc-test-va-direct PRIVATE -Wno-unused-parameter)

# E5b: the hevc VLD host layer gate (machine-independent parse/DPB
# tests + x265 corpus + staged conformance vectors).
add_executable(uc-test-va-hevc-host test_va_hevc_host.cpp)
target_link_libraries(uc-test-va-hevc-host PRIVATE
    ucodec_internal GTest::gtest GTest::gtest_main ${UCODEC_TEST_CORPUS_LIBS})
target_include_directories(uc-test-va-hevc-host PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}
    ${UCODEC_TEST_CORPUS_INCLUDES})
target_compile_options(uc-test-va-hevc-host PRIVATE -Wno-unused-parameter)

# E5c: the vp9 host layer gate (no-parameter-set family: inline
# uncompressed header + 8-slot refresh ring + framing).
add_executable(uc-test-va-vp9-host test_va_vp9_host.cpp)
target_link_libraries(uc-test-va-vp9-host PRIVATE
    ucodec_internal GTest::gtest GTest::gtest_main ${UCODEC_TEST_CORPUS_LIBS})
target_include_directories(uc-test-va-vp9-host PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}
    ${UCODEC_TEST_CORPUS_INCLUDES})
target_compile_options(uc-test-va-vp9-host PRIVATE -Wno-unused-parameter)

foreach(t uc-test-probe uc-test-api uc-test-encoder-ram uc-test-decoder-ram
         uc-test-nvenc uc-test-dmabuf uc-test-pkts uc-fallback-runner
         uc-test-perf uc-test-color-info uc-test-node-select)
    target_link_libraries(${t} PRIVATE ucodec_internal GTest::gtest GTest::gtest_main)
    target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${t} PRIVATE -Wno-unused-parameter)
endforeach()

# The plugin must exist before any of these binaries run (CTest env below
# points at its build directory).
foreach(t uc-test-probe uc-test-api uc-test-encoder-ram uc-test-decoder-ram
         uc-test-nvenc uc-test-dmabuf uc-test-pkts uc-fallback-runner
         uc-test-perf uc-test-color-info uc-test-node-select
         uc-test-va-host uc-test-va-hevc-host uc-test-va-vp9-host
         uc-test-va-direct uc-test-crossval-nv)
    add_dependencies(${t} ucodec_26x)
endforeach()

# node_select exercises the pure P1-10 rule and reads the trial streams
# through the internal codec table.
target_include_directories(uc-test-node-select PRIVATE ${CMAKE_SOURCE_DIR}/src)

# Packet-format tests read the src/ parse headers directly.
target_include_directories(uc-test-pkts PRIVATE ${CMAKE_SOURCE_DIR}/src)

# color_info drives the public-layer AV1 tracker with a hand-built
# sequence header (identity-matrix sRGB has no encoder in the fleet).
target_include_directories(uc-test-color-info PRIVATE ${CMAKE_SOURCE_DIR}/src)

# api_boundary pins the internal IEncoderImpl::request_keyframe() default
# (P1-1): no shipped engine leaves it un-overridden, so the "no knob =>
# UNSUPPORTED" contract is only observable through the interface itself.
target_include_directories(uc-test-api PRIVATE ${CMAKE_SOURCE_DIR}/src)

# decoder_ram generates its HEVC corpus through the x265 API directly
# (reorder-tail EOF counts, 10-bit 4:2:0, unsupported-shape refusal).
target_link_libraries(uc-test-decoder-ram PRIVATE ${UCODEC_TEST_CORPUS_LIBS})
target_include_directories(uc-test-decoder-ram PRIVATE
    ${UCODEC_TEST_CORPUS_INCLUDES})

# Pixel-format mapping (public format helpers; no external codec libs).
add_executable(uc-test-format-map test_format_map.cpp)
target_link_libraries(uc-test-format-map PRIVATE
    ucodec_internal GTest::gtest GTest::gtest_main)
target_include_directories(uc-test-format-map PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src)
target_compile_options(uc-test-format-map PRIVATE -Wno-unused-parameter)

# EGL import test: real dma-buf via GBM, offscreen GLES2 context.
pkg_check_modules(GBM QUIET IMPORTED_TARGET gbm)
if(GBM_FOUND)
    add_executable(uc-test-egl test_egl.cpp)
    target_link_libraries(uc-test-egl PRIVATE
        ucodec_internal ucodec-egl GTest::gtest GTest::gtest_main
        ${EGL_LIBRARIES} ${GLES2_LIBRARIES} ${GBM_LIBRARIES}
        ${UCODEC_TEST_CORPUS_LIBS})
    target_include_directories(uc-test-egl PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${EGL_INCLUDE_DIRS} ${GLES2_INCLUDE_DIRS}
        ${GBM_INCLUDE_DIRS} ${LIBDRM_INCLUDE_DIRS}
        ${UCODEC_TEST_CORPUS_INCLUDES})
    target_link_directories(uc-test-egl PRIVATE
        ${EGL_LIBRARY_DIRS} ${GLES2_LIBRARY_DIRS} ${GBM_LIBRARY_DIRS})
    target_compile_options(uc-test-egl PRIVATE -Wno-unused-parameter)
    add_dependencies(uc-test-egl ucodec_26x)
else()
    message(STATUS "tests: gbm not found, uc-test-egl not built")
endif()

add_test(NAME abi_exports
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/../abi/check_exports.sh
        $<TARGET_FILE:ucodec> $<TARGET_FILE:ucodec-egl>)
add_test(NAME probe COMMAND uc-test-probe)
add_test(NAME api_boundary COMMAND uc-test-api)
add_test(NAME encoder_ram COMMAND uc-test-encoder-ram)
add_test(NAME decoder_ram COMMAND uc-test-decoder-ram)
add_test(NAME color_info COMMAND uc-test-color-info)
add_test(NAME node_select COMMAND uc-test-node-select)
add_test(NAME nvenc_roundtrip COMMAND uc-test-nvenc)
add_test(NAME dmabuf_output COMMAND uc-test-dmabuf)
add_test(NAME packet_formats COMMAND uc-test-pkts)
add_test(NAME format_map COMMAND uc-test-format-map)
add_test(NAME fallback_hw_ok COMMAND uc-fallback-runner ok)
add_test(NAME fallback_no_hw COMMAND uc-fallback-runner nohw)
add_test(NAME fallback_hw_fail COMMAND uc-fallback-runner hwfail)
add_test(NAME fallback_dmabuf_no_hw COMMAND uc-fallback-runner dmabuf-nohw)
add_test(NAME va_h264_host COMMAND uc-test-va-host)
add_test(NAME va_hevc_host COMMAND uc-test-va-hevc-host)
add_test(NAME va_vp9_host COMMAND uc-test-va-vp9-host)
add_test(NAME va_direct_crossval COMMAND uc-test-va-direct)
add_test(NAME nvenc_crossval COMMAND uc-test-crossval-nv)
add_test(NAME perf_encode_1080p COMMAND uc-test-perf)

set_tests_properties(
    probe api_boundary encoder_ram decoder_ram color_info node_select
    nvenc_roundtrip dmabuf_output
    packet_formats
    fallback_hw_ok fallback_no_hw fallback_hw_fail fallback_dmabuf_no_hw
    PROPERTIES LABELS "unit")
set_tests_properties(abi_exports PROPERTIES LABELS "unit")
set_tests_properties(perf_encode_1080p PROPERTIES LABELS "unit;perf")
set_tests_properties(node_select PROPERTIES LABELS "unit")
set_tests_properties(nvenc_roundtrip PROPERTIES LABELS "unit;nvenc")
set_tests_properties(nvenc_crossval PROPERTIES LABELS "unit;nvenc")
set_tests_properties(va_h264_host PROPERTIES LABELS "unit")
set_tests_properties(va_hevc_host PROPERTIES LABELS "unit")
set_tests_properties(va_vp9_host PROPERTIES LABELS "unit")
set_tests_properties(va_direct_crossval PROPERTIES LABELS "unit")
set_tests_properties(dmabuf_output PROPERTIES LABELS "unit;dmabuf")
if(TARGET uc-test-egl)
    add_test(NAME egl_import COMMAND uc-test-egl)
    set_tests_properties(egl_import PROPERTIES LABELS "unit;dmabuf")
endif()

# Every unit test may reach the x264/x265 chain through the public API;
# point the plugin loader at the plugin build directory. Tests that set
# their own ENVIRONMENT below compose this entry explicitly.
get_property(_uc_unit_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_uc_unit_tests} PROPERTIES
    ENVIRONMENT "${_uc_plugin_env}")

# P0-4: the plugin boundary itself. Same binary, three processes because
# the loader caches its scan per process: UCODEC_PLUGIN_PATH, the XDG
# user directory, and the absent-plugin fallback.
add_executable(uc-test-plugin test_plugin.cpp)
target_link_libraries(uc-test-plugin PRIVATE
    ucodec_internal GTest::gtest GTest::gtest_main ${CMAKE_DL_LIBS})
target_include_directories(uc-test-plugin PRIVATE
    ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(uc-test-plugin PRIVATE -Wno-unused-parameter)
add_dependencies(uc-test-plugin ucodec_26x)
add_test(NAME plugin_loaded COMMAND uc-test-plugin)
set_tests_properties(plugin_loaded PROPERTIES
    ENVIRONMENT
        "XDG_DATA_HOME=${CMAKE_CURRENT_BINARY_DIR}/no-such-xdg;UCODEC_PLUGIN_PATH=$<TARGET_FILE_DIR:ucodec_26x>;UCODEC_EXPECT_PLUGIN=1"
    LABELS "unit")
add_test(NAME plugin_missing COMMAND uc-test-plugin)
set_tests_properties(plugin_missing PROPERTIES
    ENVIRONMENT
        "XDG_DATA_HOME=${CMAKE_CURRENT_BINARY_DIR}/no-such-xdg;UCODEC_PLUGIN_PATH=${CMAKE_CURRENT_BINARY_DIR}/no-such-plugin-dir;UCODEC_EXPECT_PLUGIN=0"
    LABELS "unit")
add_test(NAME plugin_user_dir COMMAND uc-test-plugin)
set_tests_properties(plugin_user_dir PROPERTIES
    ENVIRONMENT
        "XDG_DATA_HOME=${CMAKE_BINARY_DIR}/xdg-data;UCODEC_EXPECT_PLUGIN=1;UCODEC_EXPECT_USER_DIR=1"
    LABELS "unit")

# GPU serialization: every test that can open a device session (probe
# trials, VAAPI/NVDEC legs, dma-buf/EGL imports, encode perf which prefers
# hardware) takes the same resource lock, so `ctest -jN` never drives two
# hardware sessions at once. Concurrent NVDEC sessions are a documented
# latch artifact (TESTING.md "GPU tests must be serial"), not a product
# bug; a serial failure stays a real failure.
set(_gpu_unit_tests
    probe node_select decoder_ram nvenc_roundtrip dmabuf_output
    fallback_hw_ok fallback_no_hw fallback_hw_fail fallback_dmabuf_no_hw
    va_direct_crossval nvenc_crossval perf_encode_1080p)
set_tests_properties(${_gpu_unit_tests} PROPERTIES RESOURCE_LOCK gpu)
if(TARGET uc-test-egl)
    set_tests_properties(egl_import PROPERTIES RESOURCE_LOCK gpu)
endif()

# x264 single-thread baseline per the S1 gate
set_tests_properties(perf_encode_1080p PROPERTIES
    ENVIRONMENT "UCODEC_ENC_THREADS=1;${_uc_plugin_env}")

# ASan gate (S3): LSan must stay silent on ucodec's own allocations.
# Third-party teardown leaks are suppressed via tests/lsan-suppressions.txt.
if(UCODEC_ENABLE_ASAN)
    set(_lsan_env
        "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/../lsan-suppressions.txt")
    foreach(t IN ITEMS probe api_boundary encoder_ram decoder_ram
                     color_info node_select nvenc_roundtrip nvenc_crossval
                     dmabuf_output
                     packet_formats fallback_hw_ok
                     fallback_no_hw fallback_hw_fail fallback_dmabuf_no_hw
                     va_h264_host va_direct_crossval va_hevc_host
                     va_vp9_host)
        set_tests_properties(${t} PROPERTIES
            ENVIRONMENT "${_lsan_env};${_uc_plugin_env}")
    endforeach()
    set_tests_properties(perf_encode_1080p PROPERTIES ENVIRONMENT
        "UCODEC_ENC_THREADS=1;${_lsan_env};${_uc_plugin_env}")
    if(TARGET uc-test-egl)
        set_tests_properties(egl_import PROPERTIES
            ENVIRONMENT "${_lsan_env};${_uc_plugin_env}")
    endif()
    set_tests_properties(plugin_loaded PROPERTIES
        ENVIRONMENT
            "XDG_DATA_HOME=${CMAKE_CURRENT_BINARY_DIR}/no-such-xdg;UCODEC_PLUGIN_PATH=$<TARGET_FILE_DIR:ucodec_26x>;UCODEC_EXPECT_PLUGIN=1;${_lsan_env}")
    set_tests_properties(plugin_missing PROPERTIES
        ENVIRONMENT
            "XDG_DATA_HOME=${CMAKE_CURRENT_BINARY_DIR}/no-such-xdg;UCODEC_PLUGIN_PATH=${CMAKE_CURRENT_BINARY_DIR}/no-such-plugin-dir;UCODEC_EXPECT_PLUGIN=0;${_lsan_env}")
    set_tests_properties(plugin_user_dir PROPERTIES
        ENVIRONMENT
            "XDG_DATA_HOME=${CMAKE_BINARY_DIR}/xdg-data;UCODEC_EXPECT_PLUGIN=1;UCODEC_EXPECT_USER_DIR=1;${_lsan_env}")
endif()
