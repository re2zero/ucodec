# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
add_executable(ucodec-ra-harness main.cpp)
target_link_libraries(ucodec-ra-harness PRIVATE
    ucodec
    ucodec-egl
    ${EGL_LIBRARIES}
    ${GLES2_LIBRARIES}
    Threads::Threads
)
target_include_directories(ucodec-ra-harness PRIVATE
    ${EGL_INCLUDE_DIRS}
    ${GLES2_INCLUDE_DIRS}
)
target_link_directories(ucodec-ra-harness PRIVATE
    ${EGL_LIBRARY_DIRS} ${GLES2_LIBRARY_DIRS})
