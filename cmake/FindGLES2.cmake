# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# FindGLES2.cmake - locate GLESv2 via pkg-config (S3 dmabuf import).
#
# Sets: GLES2_FOUND, GLES2_INCLUDE_DIRS, GLES2_LIBRARIES

include(FindPkgConfig)

pkg_check_modules(GLES2_PC QUIET IMPORTED_TARGET glesv2)

set(GLES2_FOUND ${GLES2_PC_FOUND})
set(GLES2_INCLUDE_DIRS ${GLES2_PC_INCLUDE_DIRS})
set(GLES2_LIBRARIES ${GLES2_PC_LIBRARIES})
set(GLES2_LIBRARY_DIRS ${GLES2_PC_LIBRARY_DIRS})

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(GLES2 REQUIRED_VARS GLES2_LIBRARIES)

mark_as_advanced(GLES2_INCLUDE_DIRS GLES2_LIBRARIES)
