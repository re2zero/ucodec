# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# P2-2 libFuzzer targets + ctest smoke entries.
#
# The targets compile the host parsers directly (not libucodec.so: its
# public surface is the C API only since P2-1). UCODEC_BUILD_FUZZERS is
# OFF by default because it requires clang/libFuzzer; CI builds it in a
# dedicated job and runs the smoke entries below.

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR
        "ucodec: UCODEC_BUILD_FUZZERS requires clang (libFuzzer); the "
        "current compiler is ${CMAKE_CXX_COMPILER_ID}. Configure a clang "
        "build tree or leave the option OFF.")
endif()

# Shared parser objects with coverage instrumentation. -fuzzer-no-link
# instruments edges without pulling the fuzzer main into the library.
set(_fuzz_support_src
    ${CMAKE_SOURCE_DIR}/src/parse/extradata.cpp
    ${CMAKE_SOURCE_DIR}/src/parse/h264_ps.cpp
    ${CMAKE_SOURCE_DIR}/src/parse/hevc_ps.cpp
    ${CMAKE_SOURCE_DIR}/src/parse/vp9_frame.cpp
    ${CMAKE_SOURCE_DIR}/src/sw/hevc_shape_gate.cpp
    ${CMAKE_SOURCE_DIR}/src/common/log.cpp
)
add_library(ucodec_fuzz_support STATIC ${_fuzz_support_src})
target_include_directories(ucodec_fuzz_support PUBLIC
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(ucodec_fuzz_support PRIVATE
    -fsanitize=fuzzer-no-link,address -g -O1 -fno-omit-frame-pointer)

# Harness -> seed-corpus bucket. The buckets are written by the seed
# generator below (names match tests/fuzz/seed_corpus.cpp).
set(_fuzz_targets
    fuzz_mp4_to_annexb:mp4toannexb
    fuzz_h264_ps:h264_ps
    fuzz_hevc_ps:hevc_ps
    fuzz_vp9_header:vp9_header
    fuzz_hevc_extradata:hevc_extradata
)

foreach(entry ${_fuzz_targets})
    string(REPLACE ":" ";" parts "${entry}")
    list(GET parts 0 target)
    add_executable(${target} ${target}.cpp)
    target_link_libraries(${target} PRIVATE ucodec_fuzz_support)
    target_compile_options(${target} PRIVATE
        -fsanitize=fuzzer,address -g -O1 -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=fuzzer,address)
endforeach()

# Deterministic seed corpus: a tiny keyframe-only stream per codec from
# the in-repo corpus generator (the same x264/x265/libvpx dev files the
# main build already requires) plus xorshift bytes. Optional conformance
# directories can be added manually:
#   uc-fuzz-seedgen <build>/tests/fuzz/corpus <dir-with-elementary-streams>
add_executable(uc-fuzz-seedgen seed_corpus.cpp)
target_include_directories(uc-fuzz-seedgen PRIVATE
    ${CMAKE_SOURCE_DIR}/tests/unit
    ${CMAKE_SOURCE_DIR}/src
    ${X264_INCLUDE_DIR} ${X265_INCLUDE_DIR} ${VPX_INCLUDE_DIR})
target_link_libraries(uc-fuzz-seedgen PRIVATE
    ${X264_LIBRARY} ${X265_LIBRARY} ${VPX_LIBRARY})

set(_fuzz_corpus ${CMAKE_CURRENT_BINARY_DIR}/corpus)
add_test(NAME fuzz_seed_corpus
    COMMAND uc-fuzz-seedgen ${_fuzz_corpus})
set_tests_properties(fuzz_seed_corpus PROPERTIES
    FIXTURES_SETUP fuzz_corpus LABELS "fuzz")

foreach(entry ${_fuzz_targets})
    string(REPLACE ":" ";" parts "${entry}")
    list(GET parts 0 target)
    list(GET parts 1 bucket)
    add_test(NAME ${target}_smoke
        COMMAND ${target} -runs=3000 -max_len=65536
                ${_fuzz_corpus}/${bucket})
    set_tests_properties(${target}_smoke PROPERTIES
        FIXTURES_REQUIRED fuzz_corpus LABELS "fuzz")
endforeach()
