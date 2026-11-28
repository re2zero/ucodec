# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
add_executable(ucodec-encode-harness main.cpp)
target_link_libraries(ucodec-encode-harness PRIVATE
    ucodec
)
