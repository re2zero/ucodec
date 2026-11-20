# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# FindFFmpeg.cmake - locate FFmpeg development packages via pkg-config.
#
# Usage:
#   find_package(FFmpeg REQUIRED COMPONENTS avcodec avutil)   # library
#   find_package(FFmpeg REQUIRED COMPONENTS avformat)         # tests only
#
# Sets:
#   FFmpeg_FOUND
#   FFMPEG_INCLUDE_DIRS
#   FFMPEG_LIBRARIES        (unversioned: avcodec avutil ...)
#   FFMPEG_LIBRARY_DIRS
#   FFMPEG_<COMPONENT>_FOUND
#
# Note: avformat is a test/example-only dependency; the library itself
# must never link it (no demux/mux in libucodec).

include(FindPkgConfig)

set(_FFMPEG_KNOWN avcodec avutil avformat swscale swresample)
set(FFMPEG_INCLUDE_DIRS "")
set(FFMPEG_LIBRARIES "")
set(FFMPEG_LIBRARY_DIRS "")
set(FFmpeg_FOUND TRUE)

foreach(_comp IN LISTS FFmpeg_FIND_COMPONENTS)
    if(NOT _comp IN_LIST _FFMPEG_KNOWN)
        message(FATAL_ERROR "FindFFmpeg: unknown component ${_comp}")
    endif()
    pkg_check_modules(FFMPEG_${_comp} QUIET IMPORTED_TARGET lib${_comp})
    if(FFMPEG_${_comp}_FOUND)
        set(FFMPEG_${_comp}_FOUND TRUE)   # canonical spelling for FPHSA
        list(APPEND FFMPEG_INCLUDE_DIRS ${FFMPEG_${_comp}_INCLUDE_DIRS})
        list(APPEND FFMPEG_LIBRARIES ${FFMPEG_${_comp}_LIBRARIES})
        list(APPEND FFMPEG_LIBRARY_DIRS ${FFMPEG_${_comp}_LIBRARY_DIRS})
    else()
        set(FFMPEG_${_comp}_FOUND FALSE)
        if(FFmpeg_FIND_REQUIRED_${_comp})
            set(FFmpeg_FOUND FALSE)
            message(WARNING "FindFFmpeg: lib${_comp} not found via pkg-config")
        endif()
    endif()
endforeach()

if(FFMPEG_INCLUDE_DIRS)
    list(REMOVE_DUPLICATES FFMPEG_INCLUDE_DIRS)
endif()
if(FFMPEG_LIBRARIES)
    list(REMOVE_DUPLICATES FFMPEG_LIBRARIES)
endif()

if(NOT FFmpeg_FOUND)
    message(FATAL_ERROR "FindFFmpeg: required components missing")
endif()
set(FFmpeg_FOUND TRUE)   # conventional spelling for callers

mark_as_advanced(FFMPEG_INCLUDE_DIRS FFMPEG_LIBRARIES FFMPEG_LIBRARY_DIRS)
