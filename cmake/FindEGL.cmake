# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# FindEGL.cmake - locate EGL via pkg-config (S3 dmabuf import).
#
# Sets: EGL_FOUND, EGL_INCLUDE_DIRS, EGL_LIBRARIES

include(FindPkgConfig)

pkg_check_modules(EGL_PC QUIET IMPORTED_TARGET egl)

set(EGL_FOUND ${EGL_PC_FOUND})
set(EGL_INCLUDE_DIRS ${EGL_PC_INCLUDE_DIRS})
set(EGL_LIBRARIES ${EGL_PC_LIBRARIES})
set(EGL_LIBRARY_DIRS ${EGL_PC_LIBRARY_DIRS})

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(EGL REQUIRED_VARS EGL_LIBRARIES)

mark_as_advanced(EGL_INCLUDE_DIRS EGL_LIBRARIES)
