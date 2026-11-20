# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
add_executable(ucodec-encode-harness main.cpp)
target_link_libraries(ucodec-encode-harness PRIVATE
    ucodec
    ${FFMPEG_avformat_LIBRARIES}
    ${FFMPEG_avcodec_LIBRARIES}
    ${FFMPEG_avutil_LIBRARIES}
)
target_include_directories(ucodec-encode-harness PRIVATE
    ${FFMPEG_INCLUDE_DIRS}
)
target_link_directories(ucodec-encode-harness PRIVATE ${FFMPEG_LIBRARY_DIRS})
