# SPDX-License-Identifier: MIT OR Apache-2.0
# SPDX-FileCopyrightText: 2026 ucodec project contributors
# CPack / CPackDeb configuration.
# Produces: libucodec<N> (runtime), libucodec-egl<N> (EGL helper),
# libucodec-dev (headers + .so symlinks), where <N> = the SONAME major
# (derived from PROJECT_VERSION_MAJOR below - a 1.0.0 release produces
# libucodec1 automatically). The static debhelper recipe in debian/
# needs the routine Debian package rename at a SONAME bump instead.

set(CPACK_PACKAGE_NAME "ucodec")
set(CPACK_PACKAGE_VENDOR "ucodec project")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Hardware-first H.264/HEVC/VP9/AV1 codec library for Linux (VAAPI + direct software engines)")
# NVENC builds carry a "+nvenc" version suffix (S7, DESIGN §3.5 debt):
# same SONAME, but the distribution artifact is unambiguous - default
# and NVENC debs can share a directory, and the dev package's
# (= ${CPACK_PACKAGE_VERSION}) pin follows automatically.
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
if(UCODEC_ENABLE_NVENC)
    string(APPEND CPACK_PACKAGE_VERSION "+nvenc")
endif()
set(CPACK_PACKAGE_CONTACT "ucodec maintainers <ucodec@localhost>")

# Binary package names follow the SONAME major (same rule as the
# SOVERSION target property in CMakeLists.txt) - never hardcode the
# digit here, so a major bump needs zero CPack-side changes.
set(_soname_major "${PROJECT_VERSION_MAJOR}")

set(CPACK_GENERATOR DEB)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_ALL runtime dev egl)

# -- runtime: libucodec<N> ----------------------------------------------
set(CPACK_DEBIAN_RUNTIME_PACKAGE_NAME "libucodec${_soname_major}")
set(CPACK_DEBIAN_RUNTIME_PACKAGE_SECTION "libs")
set(CPACK_DEBIAN_RUNTIME_PACKAGE_PRIORITY "optional")
# dpkg-shlibdeps computes Depends: libva2, libdrm2, libx264*, libx265*,
# libvpx*, libdav1d*, libde265*, libopenh264*, libSvtAv1Enc*, libc6 ...
# Prefix-based builds (the no-root dpkg-deb -x path) keep those libraries
# outside the system search paths; hand the dirs to dpkg-shlibdeps so the
# NEEDED sonames resolve. Distro builds with dpkg-installed packages need
# nothing here.
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS_PRIVATE_DIRS "")
foreach(_dep_prefix IN ITEMS "${UCODEC_SW_DEPS_PREFIX}"
        "${UCODEC_CODEC_DEPS_PREFIX}")
    if(_dep_prefix)
        foreach(_dep_libdir IN ITEMS
                "${_dep_prefix}/usr/lib/x86_64-linux-gnu"
                "${_dep_prefix}/usr/lib")
            if(IS_DIRECTORY "${_dep_libdir}")
                list(APPEND CPACK_DEBIAN_PACKAGE_SHLIBDEPS_PRIVATE_DIRS
                     "${_dep_libdir}")
            endif()
        endforeach()
    endif()
endforeach()
set(CPACK_DEBIAN_RUNTIME_PACKAGE_SHLIBDEPS ON)

# -- egl: libucodec-egl<N> (S3) ------------------------------------------
set(CPACK_DEBIAN_EGL_PACKAGE_NAME "libucodec-egl${_soname_major}")
set(CPACK_DEBIAN_EGL_PACKAGE_SECTION "libs")
set(CPACK_DEBIAN_EGL_PACKAGE_PRIORITY "optional")
# shlibdeps: libegl1, libgles2, libc6
set(CPACK_DEBIAN_EGL_PACKAGE_SHLIBDEPS ON)

# -- dev: libucodec-dev --------------------------------------------------
set(CPACK_DEBIAN_DEV_PACKAGE_NAME "libucodec-dev")
set(CPACK_DEBIAN_DEV_PACKAGE_SECTION "libdevel")
set(CPACK_DEBIAN_DEV_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_DEV_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_DEV_PACKAGE_DEPENDS
    "libucodec${_soname_major} (= ${CPACK_PACKAGE_VERSION}), libucodec-egl${_soname_major} (= ${CPACK_PACKAGE_VERSION})")

set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "${CPACK_PACKAGE_CONTACT}")
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")

include(CPack)
