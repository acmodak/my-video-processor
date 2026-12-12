# SPDX-License-Identifier: GPL-3.0-or-later
# Debian packages (Ubuntu 24.04), made with `cpack` after a build configured with
# -DCMAKE_INSTALL_PREFIX=/usr. scripts/build-packages.sh does the whole thing.
#
#   kestrel           kestreld, web UI, kestrel-play, services, tools (DeckLink
#                     capture included when built with the SDK headers; the
#                     Desktop Video driver is found at run time)
#   kestrel-tensorrt  the RIFE/TensorRT plugin; needs NVIDIA's TensorRT and CUDA
#                     runtime libraries, which users install from NVIDIA

set(CPACK_GENERATOR DEB)
set(CPACK_PACKAGE_NAME kestrel)
set(CPACK_PACKAGE_VERSION "${KESTREL_PACKAGE_VERSION}")
set(CPACK_PACKAGE_VENDOR "Kestrel project")
set(CPACK_PACKAGE_CONTACT "Kestrel project <https://github.com/acmodak/kestrel-video-processor/issues>")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/acmodak/kestrel-video-processor")
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
set(CPACK_OUTPUT_FILE_PREFIX "${CMAKE_BINARY_DIR}/packages")
set(CPACK_STRIP_FILES ON)

set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_ALL kestrel)
if(KESTREL_WITH_TENSORRT)
  list(APPEND CPACK_COMPONENTS_ALL tensorrt)
endif()
if(KESTREL_WITH_NCNN)
  list(APPEND CPACK_COMPONENTS_ALL ncnn)
endif()

set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)   # name_version_arch.deb
set(CPACK_DEBIAN_PACKAGE_VERSION "${KESTREL_PACKAGE_VERSION}")
set(CPACK_DEBIAN_PACKAGE_RELEASE "")
set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE amd64)
set(CPACK_DEBIAN_PACKAGE_SECTION video)
set(CPACK_DEBIAN_PACKAGE_PRIORITY optional)
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "${CPACK_PACKAGE_CONTACT}")
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "${CPACK_PACKAGE_HOMEPAGE_URL}")
set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)

# kestrel
set(CPACK_DEBIAN_KESTREL_PACKAGE_NAME kestrel)
set(CPACK_DEBIAN_KESTREL_PACKAGE_SHLIBDEPS ON)   # library dependencies worked out from kestreld
set(CPACK_DEBIAN_KESTREL_PACKAGE_DEPENDS "python3, fonts-dejavu-core, passwd")
set(CPACK_DEBIAN_KESTREL_PACKAGE_RECOMMENDS "python3-pil")  # smaller previews in the web UI (JPEG)
set(CPACK_DEBIAN_KESTREL_PACKAGE_SUGGESTS "kestrel-tensorrt, kestrel-ncnn, kodi")
set(CPACK_DEBIAN_KESTREL_DESCRIPTION "Real-time HDR video processor for projectors
Kestrel plays films (launched from Kodi) and processes HDMI capture
(Blackmagic DeckLink) on an NVIDIA GPU: look-ahead tone mapping, aspect
ratio handling, geometry correction, subtitles, motion interpolation,
3D LUTs and a calibration pattern generator, with a web UI on port 8080.
.
This is a test build: it has not yet been run on real hardware.")
set(CPACK_DEBIAN_KESTREL_PACKAGE_CONTROL_EXTRA
  "${CMAKE_SOURCE_DIR}/packaging/debian/kestrel/postinst;${CMAKE_SOURCE_DIR}/packaging/debian/kestrel/prerm;${CMAKE_SOURCE_DIR}/packaging/debian/kestrel/postrm")

# kestrel-tensorrt (NVIDIA's libraries are not Debian/Ubuntu packages with
# stable names across their repositories, so they are documented, not Depends)
set(CPACK_DEBIAN_TENSORRT_PACKAGE_NAME kestrel-tensorrt)
set(CPACK_DEBIAN_TENSORRT_PACKAGE_SHLIBDEPS OFF)
set(CPACK_DEBIAN_TENSORRT_PACKAGE_DEPENDS "kestrel (= ${KESTREL_PACKAGE_VERSION})")
set(CPACK_DEBIAN_TENSORRT_DESCRIPTION "RIFE motion estimation on TensorRT for Kestrel
Plugin that lets Kestrel measure motion with a RIFE model on the GPU.
Needs NVIDIA's TensorRT ${KESTREL_TENSORRT_MAJOR} and CUDA ${KESTREL_CUDA_MAJOR} runtime
libraries (libnvinfer.so.${KESTREL_TENSORRT_MAJOR}, libcudart.so.${KESTREL_CUDA_MAJOR}),
installed from NVIDIA. See /usr/share/doc/kestrel/install.md.")
set(CPACK_DEBIAN_TENSORRT_PACKAGE_CONTROL_EXTRA
  "${CMAKE_SOURCE_DIR}/packaging/debian/kestrel-tensorrt/postinst;${CMAKE_SOURCE_DIR}/packaging/debian/kestrel-tensorrt/postrm")

set(CPACK_DEBIAN_NCNN_PACKAGE_NAME kestrel-ncnn)
set(CPACK_DEBIAN_NCNN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_NCNN_PACKAGE_DEPENDS "kestrel (= ${KESTREL_PACKAGE_VERSION}), libvulkan1")
set(CPACK_DEBIAN_NCNN_DESCRIPTION "RIFE motion estimation on Vulkan (ncnn) for Kestrel
Plugin that lets Kestrel measure motion with a RIFE model on any GPU with a
Vulkan driver, including NVIDIA GTX 9xx/10xx cards that TensorRT no longer
supports. ncnn (BSD 3-Clause) is built in; nothing else to install.
See /usr/share/doc/kestrel/install.md.")
set(CPACK_DEBIAN_NCNN_PACKAGE_CONTROL_EXTRA
  "${CMAKE_SOURCE_DIR}/packaging/debian/kestrel-ncnn/postinst;${CMAKE_SOURCE_DIR}/packaging/debian/kestrel-ncnn/postrm")

install(FILES packaging/debian/copyright DESTINATION share/doc/kestrel COMPONENT kestrel)
install(FILES packaging/debian/copyright DESTINATION share/doc/kestrel-tensorrt COMPONENT tensorrt)
if(KESTREL_WITH_NCNN)
  # ncnn and glslang are linked into the plugin: their licences go into its
  # copyright file (minimal Ubuntu installs keep only that file of /usr/share/doc).
  file(READ "${CMAKE_SOURCE_DIR}/packaging/debian/copyright" _cr)
  foreach(_part ncnn glslang)
    set(_lic "${NCNN_DIR}/share/licenses/${_part}-LICENSE.txt")
    if(NOT EXISTS "${_lic}")
      message(FATAL_ERROR "${_lic} missing: build ncnn with scripts/build-ncnn.sh")
    endif()
    file(READ "${_lic}" _text)
    string(APPEND _cr "\n\nThe kestrel-ncnn plugin contains ${_part}, under these terms:\n\n${_text}")
  endforeach()
  file(WRITE "${CMAKE_BINARY_DIR}/kestrel-ncnn-copyright" "${_cr}")
  install(FILES "${CMAKE_BINARY_DIR}/kestrel-ncnn-copyright" DESTINATION share/doc/kestrel-ncnn
          RENAME copyright COMPONENT ncnn)
endif()

include(CPack)
