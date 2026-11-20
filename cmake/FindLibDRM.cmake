# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# FindLibDRM.cmake - locate libdrm via pkg-config (S3 DMA-BUF import).
#
# Sets: LIBDRM_FOUND, LIBDRM_INCLUDE_DIRS, LIBDRM_LIBRARIES

include(FindPkgConfig)

pkg_check_modules(LIBDRM_PC QUIET IMPORTED_TARGET libdrm)

set(LIBDRM_FOUND ${LIBDRM_PC_FOUND})
set(LIBDRM_INCLUDE_DIRS ${LIBDRM_PC_INCLUDE_DIRS})
set(LIBDRM_LIBRARIES ${LIBDRM_PC_LIBRARIES})

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(LibDRM REQUIRED_VARS LIBDRM_LIBRARIES)

mark_as_advanced(LIBDRM_INCLUDE_DIRS LIBDRM_LIBRARIES)
