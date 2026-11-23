# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
add_executable(ucodec-player-harness main.cpp)
target_link_libraries(ucodec-player-harness PRIVATE
    ucodec
    ucodec-egl
    ${EGL_LIBRARIES}
    ${GLES2_LIBRARIES}
    ${FFMPEG_avformat_LIBRARIES}
    ${FFMPEG_avcodec_LIBRARIES}
    ${FFMPEG_avutil_LIBRARIES}
)
target_include_directories(ucodec-player-harness PRIVATE
    ${FFMPEG_INCLUDE_DIRS}
    ${EGL_INCLUDE_DIRS}
    ${GLES2_INCLUDE_DIRS}
)
target_link_directories(ucodec-player-harness PRIVATE
    ${FFMPEG_LIBRARY_DIRS} ${EGL_LIBRARY_DIRS} ${GLES2_LIBRARY_DIRS})
