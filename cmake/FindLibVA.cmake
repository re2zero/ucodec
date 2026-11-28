# SPDX-License-Identifier: LGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# FindLibVA.cmake - locate libva (core + drm backend) via pkg-config.
#
# Sets:
#   LIBVA_FOUND, LIBVA_INCLUDE_DIRS, LIBVA_LIBRARIES
#   LIBVA_DRM_FOUND (component DRM)
#
# Usage: find_package(LibVA REQUIRED COMPONENTS DRM)

include(FindPkgConfig)

pkg_check_modules(LIBVA_PC QUIET IMPORTED_TARGET libva)
set(LIBVA_FOUND ${LIBVA_PC_FOUND})
set(LIBVA_INCLUDE_DIRS ${LIBVA_PC_INCLUDE_DIRS})
set(LIBVA_LIBRARIES ${LIBVA_PC_LIBRARIES})

if("DRM" IN_LIST LibVA_FIND_COMPONENTS)
    pkg_check_modules(LIBVA_DRM_PC QUIET IMPORTED_TARGET libva-drm)
    set(LIBVA_DRM_FOUND ${LIBVA_DRM_PC_FOUND})
    if(LIBVA_DRM_FOUND)
        list(APPEND LIBVA_INCLUDE_DIRS ${LIBVA_DRM_PC_INCLUDE_DIRS})
        list(APPEND LIBVA_LIBRARIES ${LIBVA_DRM_PC_LIBRARIES})
    elseif(LibVA_FIND_REQUIRED_DRM)
        message(FATAL_ERROR "FindLibVA: libva-drm not found")
    endif()
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(LibVA REQUIRED_VARS LIBVA_LIBRARIES)

mark_as_advanced(LIBVA_INCLUDE_DIRS LIBVA_LIBRARIES)
