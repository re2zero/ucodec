# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
add_executable(ucodec-player-harness main.cpp)
target_link_libraries(ucodec-player-harness PRIVATE
    ucodec
    ucodec-egl
    ${EGL_LIBRARIES}
    ${GLES2_LIBRARIES}
)
target_include_directories(ucodec-player-harness PRIVATE
    ${EGL_INCLUDE_DIRS}
    ${GLES2_INCLUDE_DIRS}
)
target_link_directories(ucodec-player-harness PRIVATE
    ${EGL_LIBRARY_DIRS} ${GLES2_LIBRARY_DIRS})
