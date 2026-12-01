# SPDX-License-Identifier: LGPL-3.0-or-later
cmake_minimum_required(VERSION 3.16)

project(ucodec
    VERSION 0.4.0
    DESCRIPTION "Linux hardware-first codec library (VAAPI/NVENC + direct software engines)"
    LANGUAGES C CXX)

# The public header carries the only compile-time version a plain C
# consumer sees (UCODEC_VERSION_*). Hard-check it against project(VERSION)
# at configure time so a version bump cannot silently leave the header
# behind (0.3.2 was the first drift: project 0.3.2, header 0.3.1).
set(_ucodec_header_version "")
foreach(_part MAJOR MINOR PATCH)
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/include/ucodec/ucodec.h"
         _ucodec_ver_line
         REGEX "^#define UCODEC_VERSION_${_part} +[0-9]+$")
    if(NOT _ucodec_ver_line)
        message(FATAL_ERROR
            "ucodec: include/ucodec/ucodec.h is missing "
            "UCODEC_VERSION_${_part}")
    endif()
    string(REGEX MATCH "[0-9]+$" _ucodec_ver_num "${_ucodec_ver_line}")
    if(_ucodec_header_version STREQUAL "")
        set(_ucodec_header_version "${_ucodec_ver_num}")
    else()
        string(APPEND _ucodec_header_version ".${_ucodec_ver_num}")
    endif()
endforeach()
if(NOT _ucodec_header_version STREQUAL "${PROJECT_VERSION}")
    message(FATAL_ERROR
        "ucodec: public header version ${_ucodec_header_version} != "
        "project version ${PROJECT_VERSION}; update "
        "include/ucodec/ucodec.h")
endif()
# Re-run the check when the header itself changes (file(STRINGS) alone
# does not register a configure dependency).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/ucodec/ucodec.h")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "build type" FORCE)
endif()

option(UCODEC_BUILD_TESTS "Build unit + e2e tests" ON)
option(UCODEC_BUILD_EXAMPLES "Build example harnesses" ON)
option(UCODEC_BUILD_FUZZERS "Build libFuzzer targets (clang only)" OFF)
option(UCODEC_ENABLE_ASAN "AddressSanitizer instrumentation" OFF)
option(UCODEC_ENABLE_NVENC "NVIDIA NVENC/NVDEC paths (S2, optional)" OFF)
option(UCODEC_WERROR "Treat warnings as errors" OFF)
# x264/x265 are GPL-licensed. They live in a separate companion plugin
# (ucodec-26x), never in the LGPL core library; the core dlopens the
# plugin only when it is installed and selected.
# Naming convention for future companions: package ucodec-<family>,
# module libucodec-<family>.so, installed in <libdir>/ucodec/plugins and
# gated by UCODEC_BUILD_<FAMILY>_PLUGIN.
option(UCODEC_BUILD_26X_PLUGIN "Build the separate GPL x264/x265 plugin" ON)

include(GNUInstallDirs)

if(UCODEC_WERROR)
    add_compile_options(-Wall -Wextra -Werror)
else()
    add_compile_options(-Wall -Wextra)
endif()

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

# ---------------------------------------------------------------- deps
find_package(PkgConfig REQUIRED)
find_package(LibVA REQUIRED COMPONENTS DRM)
# S3: the EGL helper module makes libdrm headers + EGL + GLESv2 hard
# requirements of the build. It is a separate .so so the core library
# does not link EGL/GLESv2, but since 0.3.1 it ships in the same runtime
# package as the core library (players that never render do not load it).
find_package(LibDRM REQUIRED)
find_package(EGL REQUIRED)
find_package(GLES2 REQUIRED)

if(UCODEC_ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

# ---------------------------------------------------------------- lib
# The direct NV engines compile only with UCODEC_ENABLE_NVENC; nv_stubs.cpp
# keeps the symbols defined otherwise so the engine chains stay identical
# across build configurations.
#
# P2-1: one OBJECT library feeds two link products. The shared library is
# the shipped surface (hidden default visibility + version script, only
# UCODEC_API entry points exported). The static archive exists for the
# unit tests, which exercise internal host-layer classes on purpose -
# building it from the same objects keeps those symbols linkable without
# exporting them from libucodec.so.
set(UCODEC_SOURCES
    src/common/codec_table.cpp
    src/common/format.cpp
    src/common/log.cpp
    src/common/status.cpp
    src/common/handle_registry.cpp
    src/common/probe.cpp
    src/common/probe_cuda.cpp
    src/common/test_vectors.cpp
    src/engine/engine_registry.cpp
    src/engine/plugin_loader.cpp
    src/parse/extradata.cpp
    src/parse/h264_ps.cpp
    src/parse/h264_slice.cpp
    src/parse/h264_dpb.cpp
    src/parse/hevc_ps.cpp
    src/parse/hevc_slice.cpp
    src/parse/hevc_dpb.cpp
    src/parse/vp9_frame.cpp
    src/parse/color_info.cpp
    src/hw/va/va_enc_h264.cpp
    src/hw/va/va_enc_hevc.cpp
    src/hw/va/va_dec_h264.cpp
    src/hw/va/va_dec_hevc.cpp
    src/hw/va/va_dec_vp9.cpp
    src/encode/encoder.cpp
    src/decode/decoder.cpp
    src/hw/nv/nv_stubs.cpp
    src/sw/vpx_vp9.cpp
    src/sw/vpx_vp8.cpp
    src/sw/dav1d_decoder.cpp
    src/sw/hevc_shape_gate.cpp
)
add_library(ucodec_objects OBJECT ${UCODEC_SOURCES})
set_target_properties(ucodec_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_include_directories(ucodec_objects PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${LIBVA_INCLUDE_DIRS}
    ${LIBDRM_INCLUDE_DIRS}
)

add_library(ucodec SHARED $<TARGET_OBJECTS:ucodec_objects>)
add_library(ucodec::ucodec ALIAS ucodec)
# Unit-test-only link product; never installed (P2-1).
add_library(ucodec_internal STATIC $<TARGET_OBJECTS:ucodec_objects>)
target_include_directories(ucodec_internal
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
           ${CMAKE_CURRENT_SOURCE_DIR}/src)

# Link dependencies collected by the optional blocks below and applied to
# both products. PRIVATE on the static archive propagates as LINK_ONLY to
# the unit test executables, so their link line is identical to the
# shared library's NEEDED set.
set(UCODEC_RUNTIME_LIBS "")
set(UCODEC_RUNTIME_LINK_DIRS "")

if(UCODEC_ENABLE_NVENC)
    target_compile_definitions(ucodec_objects PRIVATE UCODEC_WITH_NVENC=1)
    # E1 direct engines (src/hw/nv/) compile against the ffnvcodec
    # headers (libffmpeg-nvenc-dev: nvEncodeAPI.h + dynlink_* loader
    # family). All driver libraries stay dlopen'd at runtime - no CUDA
    # SDK hard dependency (DESIGN section 3.5).
    find_path(FFNV_INCLUDE_DIR nvEncodeAPI.h
        PATH_SUFFIXES ffnvcodec
        REQUIRED
        DOC "ffnvcodec headers (libffmpeg-nvenc-dev)")
    target_include_directories(ucodec_objects PRIVATE ${FFNV_INCLUDE_DIR})
    target_sources(ucodec_objects PRIVATE
        src/hw/nv/nv_dl.cpp
        src/hw/nv/nvenc_direct.cpp
        src/hw/nv/cuvid_direct.cpp
    )
    # P1-9: NVDEC dma-buf output. Desktop NVIDIA cannot export CUDA
    # allocations as dma-bufs (CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED is
    # 0 on the fleet), so the engine allocates a linear dma-buf through
    # GBM and maps it into CUDA through EGL
    # (cuGraphicsEGLRegisterImage). Optional: a build without libgbm
    # still compiles and answers UNSUPPORTED for DMABUF output, with the
    # reason recorded.
    pkg_check_modules(GBM_CORE QUIET gbm)
    if(GBM_CORE_FOUND)
        target_sources(ucodec_objects PRIVATE src/hw/nv/nv_dmabuf.cpp)
        target_compile_definitions(ucodec_objects PRIVATE UCODEC_NV_DMABUF=1)
        target_include_directories(ucodec_objects PRIVATE
            ${EGL_INCLUDE_DIRS} ${GBM_CORE_INCLUDE_DIRS})
        list(APPEND UCODEC_RUNTIME_LIBS ${EGL_LIBRARIES} ${GBM_CORE_LIBRARIES})
        list(APPEND UCODEC_RUNTIME_LINK_DIRS
             ${EGL_LIBRARY_DIRS} ${GBM_CORE_LIBRARY_DIRS})
        message(STATUS "ucodec: NVDEC dma-buf export enabled "
                       "(gbm ${GBM_CORE_VERSION}, EGL device platform)")
    else()
        message(STATUS "ucodec: libgbm not found; NVDEC dma-buf output "
                       "reports UNSUPPORTED")
    endif()
    message(STATUS "ucodec: NVENC/NVDEC direct engines compiled in "
                   "(ffnvcodec headers: ${FFNV_INCLUDE_DIR})")
endif()

# E2: direct upstream SW engines (vpx/dav1d decode in the core;
# x264/x265 encode in the separate GPL plugin below).
# Dev files come from system packages or from an extracted dpkg tree
# (UCODEC_SW_DEPS_PREFIX, the no-root path: apt-get download +
# dpkg-deb -x). libvpx/dav1d are hard requirements: every software chain
# slot is backed by its own engine, so there is no fallback library.
set(UCODEC_SW_DEPS_PREFIX "" CACHE PATH
    "Extracted dev tree fallback (dpkg-deb -x), e.g. ~/work/sw-deps")
set(_sw_prefix_inc "")
set(_sw_prefix_lib "")
if(UCODEC_SW_DEPS_PREFIX)
    list(APPEND _sw_prefix_inc ${UCODEC_SW_DEPS_PREFIX}/usr/include)
    list(APPEND _sw_prefix_lib ${UCODEC_SW_DEPS_PREFIX}/usr/lib/x86_64-linux-gnu)
endif()
# x264/x265 are only needed by the GPL companion plugin; the core must
# configure and build without them (UCODEC_BUILD_26X_PLUGIN=OFF, or no
# dev package installed).
find_path(X264_INCLUDE_DIR x264.h HINTS ${_sw_prefix_inc})
find_library(X264_LIBRARY x264 HINTS ${_sw_prefix_lib})
find_path(X265_INCLUDE_DIR x265.h HINTS ${_sw_prefix_inc})
find_library(X265_LIBRARY x265 HINTS ${_sw_prefix_lib})
find_path(VPX_INCLUDE_DIR vpx/vpx_encoder.h HINTS ${_sw_prefix_inc})
find_library(VPX_LIBRARY vpx HINTS ${_sw_prefix_lib})
find_path(DAV1D_INCLUDE_DIR dav1d/dav1d.h HINTS ${_sw_prefix_inc})
find_library(DAV1D_LIBRARY dav1d HINTS ${_sw_prefix_lib})
if(NOT VPX_INCLUDE_DIR OR NOT VPX_LIBRARY OR
   NOT DAV1D_INCLUDE_DIR OR NOT DAV1D_LIBRARY)
    message(FATAL_ERROR
        "ucodec: libvpx/dav1d dev files are required "
        "(libvpx-dev libdav1d-dev, or set "
        "UCODEC_SW_DEPS_PREFIX to an extracted dpkg tree). "
        "Found VPX=${VPX_INCLUDE_DIR}/${VPX_LIBRARY} "
        "DAV1D=${DAV1D_INCLUDE_DIR}/${DAV1D_LIBRARY}")
endif()
target_include_directories(ucodec_objects PRIVATE
    ${VPX_INCLUDE_DIR} ${DAV1D_INCLUDE_DIR})
list(APPEND UCODEC_RUNTIME_LIBS
    ${VPX_LIBRARY} ${DAV1D_LIBRARY})
message(STATUS "ucodec: direct SW decode engines compiled in "
               "(vpx=${VPX_LIBRARY} dav1d=${DAV1D_LIBRARY})")

# Software engine tails: OpenH264 (h264 decode), libde265 (hevc
# decode) and SVT-AV1 (av1 encode). These are required: each software
# chain slot has exactly one direct engine.
set(UCODEC_CODEC_DEPS_PREFIX "" CACHE PATH
    "Extracted dev tree for OpenH264/libde265/SVT-AV1 (dpkg-deb -x)")
set(_codec_prefix_inc "")
set(_codec_prefix_lib "")
if(UCODEC_CODEC_DEPS_PREFIX)
    list(APPEND _codec_prefix_inc ${UCODEC_CODEC_DEPS_PREFIX}/usr/include)
    list(APPEND _codec_prefix_lib
         ${UCODEC_CODEC_DEPS_PREFIX}/usr/lib/x86_64-linux-gnu)
endif()
find_path(OPENH264_INCLUDE_DIR wels/codec_api.h
    HINTS ${_codec_prefix_inc} ${_sw_prefix_inc})
find_library(OPENH264_LIBRARY openh264
    HINTS ${_codec_prefix_lib} ${_sw_prefix_lib})
find_path(DE265_INCLUDE_DIR libde265/de265.h
    HINTS ${_codec_prefix_inc} ${_sw_prefix_inc})
find_library(DE265_LIBRARY de265
    HINTS ${_codec_prefix_lib} ${_sw_prefix_lib})
find_path(SVT_AV1_INCLUDE_DIR svt-av1/EbSvtAv1Enc.h
    HINTS ${_codec_prefix_inc} ${_sw_prefix_inc})
find_library(SVT_AV1_LIBRARY NAMES SvtAv1Enc libSvtAv1Enc.so.1
    HINTS ${_codec_prefix_lib} ${_sw_prefix_lib})
if(NOT OPENH264_INCLUDE_DIR OR NOT OPENH264_LIBRARY OR
   NOT DE265_INCLUDE_DIR OR NOT DE265_LIBRARY OR
   NOT SVT_AV1_INCLUDE_DIR OR NOT SVT_AV1_LIBRARY)
    message(FATAL_ERROR
        "ucodec: OpenH264/libde265/SVT-AV1 dev files are required "
        "(libopenh264-dev libde265-dev libsvtav1-dev, or set "
        "UCODEC_CODEC_DEPS_PREFIX to an extracted dpkg tree). "
        "Found OPENH264=${OPENH264_INCLUDE_DIR}/${OPENH264_LIBRARY} "
        "DE265=${DE265_INCLUDE_DIR}/${DE265_LIBRARY} "
        "SVT_AV1=${SVT_AV1_INCLUDE_DIR}/${SVT_AV1_LIBRARY}")
endif()
target_include_directories(ucodec_objects PRIVATE
    ${OPENH264_INCLUDE_DIR} ${DE265_INCLUDE_DIR} ${SVT_AV1_INCLUDE_DIR})
list(APPEND UCODEC_RUNTIME_LIBS
    ${OPENH264_LIBRARY} ${DE265_LIBRARY} ${SVT_AV1_LIBRARY})
target_sources(ucodec_objects PRIVATE
    src/sw/openh264_decoder.cpp
    src/sw/de265_decoder.cpp
    src/sw/svt_av1_encoder.cpp
)
message(STATUS "ucodec: direct software engine tails compiled in "
               "(openh264=${OPENH264_LIBRARY} de265=${DE265_LIBRARY} "
               "svt-av1=${SVT_AV1_LIBRARY})")

# E3: GPL companion plugin (x264/x265 software encoders).
# The LGPL core never links x264/x265. This module is a separate shared
# object with its own NEEDED entries, installed under
# <libdir>/ucodec/plugins and dlopen'd only when present. Absent plugin:
# the codec rows keep refusing honestly (registry placeholder).
if(UCODEC_BUILD_26X_PLUGIN)
    if(NOT X264_INCLUDE_DIR OR NOT X264_LIBRARY OR
       NOT X265_INCLUDE_DIR OR NOT X265_LIBRARY)
        message(WARNING
            "ucodec: libx264/libx265 dev files not found; "
            "the GPL companion plugin (ucodec-26x) is not built. "
            "Found X264=${X264_INCLUDE_DIR}/${X264_LIBRARY} "
            "X265=${X265_INCLUDE_DIR}/${X265_LIBRARY}")
    else()
        find_package(Threads REQUIRED)
        add_library(ucodec_26x MODULE
            src/plugin/x26x_plugin.cpp
            src/sw/x264_encoder.cpp
            src/sw/x265_encoder.cpp
            src/common/log.cpp
        )
        set_target_properties(ucodec_26x PROPERTIES
            OUTPUT_NAME ucodec-26x
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
            CXX_VISIBILITY_PRESET hidden
            C_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON
            LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ucodec_26x.map"
        )
        target_link_options(ucodec_26x PRIVATE
            "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/ucodec_26x.map")
        target_include_directories(ucodec_26x PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${X264_INCLUDE_DIR} ${X265_INCLUDE_DIR}
        )
        target_link_libraries(ucodec_26x PRIVATE
            ${X264_LIBRARY} ${X265_LIBRARY} Threads::Threads)
        target_link_directories(ucodec_26x PRIVATE ${_sw_prefix_lib})
        message(STATUS "ucodec: GPL companion plugin enabled "
                       "(x264=${X264_LIBRARY} x265=${X265_LIBRARY})")
        install(TARGETS ucodec_26x
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/ucodec/plugins
            COMPONENT gpl
        )
        # plugin_user_dir CTest entry discovers the plugin through
        # $XDG_DATA_HOME/ucodec/plugins, matching the public search order.
        set(_uc_plugin_user_dir "${CMAKE_BINARY_DIR}/xdg-data/ucodec/plugins")
        add_custom_command(TARGET ucodec_26x POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_uc_plugin_user_dir}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:ucodec_26x>"
                    "${_uc_plugin_user_dir}/libucodec-26x.so"
            COMMENT "Stage GPL plugin copy for plugin_user_dir"
        )
    endif()
endif()

set_target_properties(ucodec PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    OUTPUT_NAME ucodec
    DEFINE_SYMBOL UCODEC_EXPORTS
    # P2-1: only UCODEC_API entry points leave the .so. The version
    # script is the second belt to the per-TU hidden preset: it also
    # keeps C++ template/inline instantiations from gaining default
    # visibility through explicit attributes.
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ucodec.map"
)
target_link_options(ucodec PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/ucodec.map")

target_include_directories(ucodec
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

# Public header is self-contained C; libva and the codec libraries stay
# PRIVATE: the installed header must compile without them present.
list(APPEND UCODEC_RUNTIME_LIBS ${LIBVA_LIBRARIES} ${CMAKE_DL_LIBS})
list(APPEND UCODEC_RUNTIME_LINK_DIRS
     ${LIBVA_PC_LIBRARY_DIRS} ${LIBDRM_PC_LIBRARY_DIRS})
target_link_libraries(ucodec PRIVATE ${UCODEC_RUNTIME_LIBS})
target_link_directories(ucodec PRIVATE ${UCODEC_RUNTIME_LINK_DIRS})
target_link_libraries(ucodec_internal PRIVATE ${UCODEC_RUNTIME_LIBS})
target_link_directories(ucodec_internal PUBLIC ${UCODEC_RUNTIME_LINK_DIRS})

# ------------------------------------------------- EGL helper (S3, separate so)
# Renders dmabuf frames zero-copy. Independent of the core lib: links only
# EGL + GLESv2, no codec-library or libva dependency.
add_library(ucodec-egl SHARED src/dmabuf/egl_util.cpp)
set_target_properties(ucodec-egl PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    OUTPUT_NAME ucodec-egl
    DEFINE_SYMBOL UCODEC_EXPORTS
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/ucodec_egl.map"
)
target_link_options(ucodec-egl PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/ucodec_egl.map")
target_include_directories(ucodec-egl
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${LIBDRM_INCLUDE_DIRS}
)
target_link_libraries(ucodec-egl PRIVATE ${EGL_LIBRARIES} ${GLES2_LIBRARIES})
target_link_directories(ucodec-egl PRIVATE
    ${EGL_LIBRARY_DIRS} ${GLES2_LIBRARY_DIRS})

# ---------------------------------------------------------------- tools
add_executable(ucodec-probe tools/probe_cli/main.cpp)
target_link_libraries(ucodec-probe PRIVATE ucodec)

# ---------------------------------------------------------------- tests
if(UCODEC_BUILD_TESTS)
    enable_testing()
    find_package(GTest REQUIRED)
    add_subdirectory(tests/unit)
endif()

if(UCODEC_BUILD_EXAMPLES)
    find_package(Threads REQUIRED)
    add_subdirectory(examples/encode_harness)
    add_subdirectory(examples/player_harness)
    add_subdirectory(examples/ra_harness)
endif()

if(UCODEC_BUILD_TESTS AND UCODEC_BUILD_EXAMPLES)
    # E2E drivers shell out to the example harnesses + ffprobe
    add_subdirectory(tests/e2e)
endif()

# P2-2: fuzz targets are independent of the gtest suite; they need their
# own enable_testing() when tests are off.
if(UCODEC_BUILD_FUZZERS)
    enable_testing()
    add_subdirectory(tests/fuzz)
endif()

# ---------------------------------------------------------------- install

# The probe CLI is not part of the export set: consumers get the two
# libraries only.
install(TARGETS ucodec EXPORT ucodecTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT runtime
            NAMELINK_COMPONENT dev
)
install(TARGETS ucodec-probe
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime
)

install(FILES include/ucodec/ucodec.h include/ucodec/ucodec_egl.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/ucodec
        COMPONENT dev
)

# The EGL helper runtime rides in the core runtime package (0.3.1): one
# package carries every shipped .so. The helper keeps its own NEEDED set;
# the core library links no EGL/GLESv2 unless the optional NVENC build
# enables the P1-9 NVDEC dma-buf exporter (which needs EGL + gbm).
install(TARGETS ucodec-egl EXPORT ucodecTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT runtime
            NAMELINK_COMPONENT dev
)

# find_package(ucodec) payload (S7, dev component): imported targets
# ucodec::ucodec / ucodec::ucodec-egl. The config file carries no
# find_dependency() by design - the installed .so NEEDED entries hold
# the real deps (headers are self-contained C, see ucodecConfig.cmake.in).
include(CMakePackageConfigHelpers)

install(EXPORT ucodecTargets
    FILE ucodecTargets.cmake
    NAMESPACE ucodec::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ucodec
    COMPONENT dev
)

configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ucodecConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/ucodecConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ucodec
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/ucodecConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/ucodecConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/ucodecConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ucodec
    COMPONENT dev
)

# ---------------------------------------------------------------- pkg-config
# P2-1: relocatable .pc files. `prefix` is derived from ${pcfiledir}, so a
# staged install (e2e_dev_config, DESTDIR packaging) reports its own
# prefix instead of the configure-time one.
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(UCODEC_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
    set(UCODEC_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
endif()
file(RELATIVE_PATH UCODEC_PC_PREFIX_REL
     "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
     "${CMAKE_INSTALL_PREFIX}")
configure_file(cmake/ucodec.pc.in
               ${CMAKE_CURRENT_BINARY_DIR}/ucodec.pc @ONLY)
configure_file(cmake/ucodec-egl.pc.in
               ${CMAKE_CURRENT_BINARY_DIR}/ucodec-egl.pc @ONLY)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/ucodec.pc
    ${CMAKE_CURRENT_BINARY_DIR}/ucodec-egl.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
    COMPONENT dev
)

# Debian policy: every binary package ships /usr/share/doc/<pkg>/copyright.
# debian/copyright (DEP5, LGPL-3.0-or-later) is installed both by the CMake
# install rules below (plain `cmake --install`) and by debhelper. Package
# names follow the SONAME major, derived from PROJECT_VERSION_MAJOR (same
# rule as the SOVERSION target property) - a major bump renames the packages
# with zero changes on this side.
# NB: CMAKE_INSTALL_DOCDIR carries a <PROJECT_NAME> segment - the policy
# path is <dataroot>/doc/<package-name>, spelled out explicitly here.
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/debian/copyright
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/libucodec${PROJECT_VERSION_MAJOR}
        COMPONENT runtime
)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/debian/copyright
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/libucodec-dev
        COMPONENT dev
)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/debian/copyright
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/ucodec-26x
        COMPONENT gpl
)
