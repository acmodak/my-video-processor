cmake_minimum_required(VERSION 3.22)
project(kestrel VERSION 0.1.0 LANGUAGES C CXX)

# Kestrel: a real-time HDR video processor for Linux x86 with an Nvidia GPU.
# SPDX-License-Identifier: GPL-3.0-or-later

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(KESTREL_WITH_FFMPEG   "File player source (FFmpeg decode)"          ON)
option(KESTREL_WITH_ALSA     "Audio output for the file player (ALSA)"     ON)
option(KESTREL_WITH_X11      "Fullscreen X11 window output (with Kodi)"    ON)
option(KESTREL_WITH_V4L2     "Video4Linux2 capture (HDMI input of RK3588 boards, USB/PCIe capture cards)" ON)
option(KESTREL_WITH_WAYLAND  "Kodi as an input: its menus from a headless wlroots compositor (needs libwayland-client, libxkbcommon)" ON)
option(KESTREL_WITH_DECKLINK "Blackmagic DeckLink capture (needs the SDK headers; the driver is found at run time)" OFF)
option(KESTREL_WITH_TENSORRT "Build the RIFE/TensorRT plugin (libkestrel-rife-trt.so)" OFF)
option(KESTREL_WITH_NCNN "Build the RIFE/ncnn (Vulkan) plugin (libkestrel-rife-ncnn.so)" OFF)
option(KESTREL_BUILD_TESTS   "Unit tests"                                  ON)

set(DECKLINK_SDK_DIR "" CACHE PATH "Path to the DeckLink SDK's Linux/include directory")

# Version shown by `kestreld --version` and used for packages. Pre-release builds
# pass e.g. -DKESTREL_PACKAGE_VERSION=0.1.0~alpha20261206.77bf798 ("~" sorts
# before the final 0.1.0, so the release upgrades over every alpha).
set(KESTREL_PACKAGE_VERSION "${PROJECT_VERSION}" CACHE STRING "Version string for kestreld --version and packages")

include(GNUInstallDirs)
# Installed layout (prefix /usr for packages, /usr/local for scripts/install.sh).
set(KESTREL_PLUGIN_DIR "${CMAKE_INSTALL_PREFIX}/lib/kestrel")
set(KESTREL_DATA_DIR "${CMAKE_INSTALL_FULL_DATADIR}/kestrel")
set(KESTREL_BIN_DIR "${CMAKE_INSTALL_FULL_BINDIR}")

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)

add_compile_options(-Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter)

# ---- core library: everything that needs no GPU or device --------------------
add_library(kestrel_core STATIC
  src/core/log.cpp
  src/core/settings.cpp
  src/core/color.cpp
  src/core/realtime.cpp
  src/core/cpu_work.cpp
  src/analysis/frame_stats.cpp
  src/analysis/peak_tracker.cpp
  src/analysis/tone_curve.cpp
  src/analysis/look.cpp
  src/analysis/bars.cpp
  src/analysis/waveform.cpp
  src/geometry/placement.cpp
  src/geometry/warp_map.cpp
  src/interp/cadence.cpp
  src/interp/clock_sync.cpp
  src/interp/flow_cpu.cpp
  src/interp/flow.cpp
  src/io/cube_lut.cpp
  src/io/setup_patterns.cpp
  src/io/v4l2_format.cpp
  src/subs/tracks.cpp
  src/subs/subtitles.cpp
  src/control/projector.cpp
  src/control/pattern_gen.cpp
  src/osd/menu.cpp
  src/osd/osd_render.cpp
)
target_include_directories(kestrel_core PUBLIC src)
target_link_libraries(kestrel_core PUBLIC nlohmann_json::nlohmann_json Threads::Threads ${CMAKE_DL_LIBS})
set_source_files_properties(src/interp/flow.cpp PROPERTIES
  COMPILE_DEFINITIONS "KESTREL_PLUGIN_DIR=\"${KESTREL_PLUGIN_DIR}\"")

# Text subtitles (SRT, ASS, WebVTT) are drawn by libass. Without it, only image
# subtitles (PGS, DVD, DVB) are shown.
option(KESTREL_WITH_LIBASS "Text subtitles with libass" ON)
if(KESTREL_WITH_LIBASS)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(LIBASS REQUIRED IMPORTED_TARGET libass>=0.15)
  target_link_libraries(kestrel_core PUBLIC PkgConfig::LIBASS)
  target_compile_definitions(kestrel_core PUBLIC KESTREL_WITH_LIBASS=1)
endif()

set(KESTREL_APP_SOURCES
  src/app/kestreld.cpp
  src/app/engine.cpp
  src/io/testpattern_source.cpp
  src/io/setup_pattern_source.cpp
  src/io/y4m_sink.cpp
  src/io/remote_input.cpp
  src/control/control_socket.cpp
)
set(KESTREL_APP_LIBS kestrel_core)
set(KESTREL_APP_DEFS)

# The engine needs the GPU pipeline (libplacebo on Vulkan).
if(TRUE)
  pkg_check_modules(PLACEBO REQUIRED IMPORTED_TARGET libplacebo>=6.338)
  pkg_check_modules(VULKAN  REQUIRED IMPORTED_TARGET vulkan)
  list(APPEND KESTREL_APP_SOURCES
    src/gpu/gpu_context.cpp
    src/gpu/analyzer.cpp
    src/gpu/synth.cpp
    src/gpu/warp_pass.cpp
    src/gpu/pipeline.cpp
    src/io/display_vk.cpp
  )
  list(APPEND KESTREL_APP_LIBS PkgConfig::PLACEBO PkgConfig::VULKAN)
  list(APPEND KESTREL_APP_DEFS KESTREL_WITH_GPU=1)
endif()

if(KESTREL_WITH_X11)
  pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11 xrandr)
  list(APPEND KESTREL_APP_SOURCES src/io/window_x11.cpp)
  list(APPEND KESTREL_APP_LIBS PkgConfig::X11)
  list(APPEND KESTREL_APP_DEFS KESTREL_WITH_X11=1)
endif()

if(KESTREL_WITH_FFMPEG)
  pkg_check_modules(LIBAV REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswresample)
  list(APPEND KESTREL_APP_SOURCES src/io/ffmpeg_source.cpp src/io/pl_libav_impl.c src/io/spdif.cpp)
  list(APPEND KESTREL_APP_LIBS PkgConfig::LIBAV)
  list(APPEND KESTREL_APP_DEFS KESTREL_WITH_FFMPEG=1)
  if(KESTREL_WITH_ALSA)
    pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
    list(APPEND KESTREL_APP_SOURCES src/io/audio_alsa.cpp)
    list(APPEND KESTREL_APP_LIBS PkgConfig::ALSA)
    list(APPEND KESTREL_APP_DEFS KESTREL_WITH_ALSA=1)
  endif()
endif()

if(KESTREL_WITH_V4L2)
  list(APPEND KESTREL_APP_SOURCES src/io/v4l2_source.cpp)
  list(APPEND KESTREL_APP_DEFS KESTREL_WITH_V4L2=1)
endif()

# Kodi input: a Wayland client of the compositor Kodi runs in. The protocol
# file (MIT licence) is generated into C at build time.
if(KESTREL_WITH_WAYLAND)
  pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client xkbcommon)
  find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
  set(_gen ${CMAKE_BINARY_DIR}/wayland)
  file(MAKE_DIRECTORY ${_gen})
  # Screen copy (Kodi's pictures) and virtual keyboard (the remote's keys to Kodi).
  foreach(_p wlr-screencopy-unstable-v1 virtual-keyboard-unstable-v1)
    set(_proto ${CMAKE_SOURCE_DIR}/third_party/wlr-protocols/${_p}.xml)
    add_custom_command(
      OUTPUT ${_gen}/${_p}-client-protocol.h ${_gen}/${_p}-protocol.c
      COMMAND ${WAYLAND_SCANNER} client-header ${_proto} ${_gen}/${_p}-client-protocol.h
      COMMAND ${WAYLAND_SCANNER} private-code ${_proto} ${_gen}/${_p}-protocol.c
      DEPENDS ${_proto})
    list(APPEND KESTREL_APP_SOURCES ${_gen}/${_p}-client-protocol.h ${_gen}/${_p}-protocol.c)
  endforeach()
  # Kestrel hosting Kodi itself (io/kodi_host): server side of xdg-shell and
  # linux-dmabuf, from the system's wayland-protocols.
  pkg_check_modules(WAYLAND_SERVER REQUIRED IMPORTED_TARGET wayland-server)
  pkg_get_variable(WL_PROTOCOLS_DIR wayland-protocols pkgdatadir)
  if(NOT WL_PROTOCOLS_DIR)
    message(FATAL_ERROR "wayland-protocols not found (apt install wayland-protocols)")
  endif()
  foreach(_p xdg-shell linux-dmabuf-v1)
    if(_p STREQUAL "xdg-shell")
      set(_proto ${WL_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml)
    else()
      set(_proto ${WL_PROTOCOLS_DIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml)
    endif()
    add_custom_command(
      OUTPUT ${_gen}/${_p}-server-protocol.h ${_gen}/${_p}-server-code.c
      COMMAND ${WAYLAND_SCANNER} server-header ${_proto} ${_gen}/${_p}-server-protocol.h
      COMMAND ${WAYLAND_SCANNER} private-code ${_proto} ${_gen}/${_p}-server-code.c
      DEPENDS ${_proto})
    list(APPEND KESTREL_APP_SOURCES ${_gen}/${_p}-server-protocol.h ${_gen}/${_p}-server-code.c)
  endforeach()
  list(APPEND KESTREL_APP_SOURCES src/io/kodi_source.cpp src/io/kodi_host.cpp)
  list(APPEND KESTREL_APP_LIBS PkgConfig::WAYLAND_CLIENT PkgConfig::WAYLAND_SERVER)
  list(APPEND KESTREL_APP_DEFS KESTREL_WITH_WAYLAND=1)
  set(KESTREL_WAYLAND_INCLUDE ${_gen})
endif()

if(KESTREL_WITH_DECKLINK)
  if(NOT EXISTS "${DECKLINK_SDK_DIR}/DeckLinkAPI.h")
    message(FATAL_ERROR "Set DECKLINK_SDK_DIR to the SDK's Linux/include directory")
  endif()
  list(APPEND KESTREL_APP_SOURCES src/io/decklink_source.cpp ${DECKLINK_SDK_DIR}/DeckLinkAPIDispatch.cpp)
  list(APPEND KESTREL_APP_DEFS KESTREL_WITH_DECKLINK=1)
  list(APPEND KESTREL_APP_LIBS ${CMAKE_DL_LIBS})
endif()

add_executable(kestreld ${KESTREL_APP_SOURCES})
target_link_libraries(kestreld PRIVATE ${KESTREL_APP_LIBS})
target_compile_definitions(kestreld PRIVATE ${KESTREL_APP_DEFS} KESTREL_VERSION="${KESTREL_PACKAGE_VERSION}")
# Plugins call back into kestreld (logging), so it exports its symbols.
set_target_properties(kestreld PROPERTIES ENABLE_EXPORTS ON)
if(KESTREL_WITH_DECKLINK)
  target_include_directories(kestreld PRIVATE ${DECKLINK_SDK_DIR})
endif()
if(KESTREL_WITH_WAYLAND)
  target_include_directories(kestreld PRIVATE ${KESTREL_WAYLAND_INCLUDE})
endif()

# ---- RIFE on TensorRT: a plugin, so kestreld runs without NVIDIA's libraries ----
if(KESTREL_WITH_TENSORRT)
  set(TENSORRT_DIR "" CACHE PATH "TensorRT install prefix (with include/ and lib/), if not in a system path")
  option(KESTREL_TENSORRT_STUBS
    "Link the plugin against empty stand-ins for libnvinfer/libcudart (package builds on machines without TensorRT; needs only the headers)" OFF)
  set(KESTREL_TENSORRT_MAJOR 10 CACHE STRING "TensorRT major version the plugin is built for (stub builds)")
  set(KESTREL_CUDA_MAJOR 12 CACHE STRING "CUDA runtime major version the plugin is built for (stub builds)")
  find_path(TENSORRT_INCLUDE NvInfer.h HINTS ${TENSORRT_DIR}/include REQUIRED)

  add_library(kestrel_rife_trt MODULE src/interp/flow_tensorrt.cpp)
  set_target_properties(kestrel_rife_trt PROPERTIES OUTPUT_NAME kestrel-rife-trt PREFIX lib)
  target_include_directories(kestrel_rife_trt PRIVATE src)
  target_include_directories(kestrel_rife_trt SYSTEM PRIVATE ${TENSORRT_INCLUDE})
  target_link_libraries(kestrel_rife_trt PRIVATE nlohmann_json::nlohmann_json)

  if(KESTREL_TENSORRT_STUBS)
    set(CUDA_INCLUDE_DIR "" CACHE STRING "Directories with the CUDA runtime headers, ;-separated (stub builds)")
    target_include_directories(kestrel_rife_trt SYSTEM PRIVATE ${CUDA_INCLUDE_DIR})
    # The stand-ins define nothing, so keep the linker from dropping them.
    target_link_options(kestrel_rife_trt PRIVATE "-Wl,--no-as-needed")
    # Empty libraries carrying NVIDIA's sonames: the plugin records the right
    # DT_NEEDED entries and resolves the real libraries on the user's machine.
    foreach(stub nvinfer:libnvinfer.so.${KESTREL_TENSORRT_MAJOR} cudart:libcudart.so.${KESTREL_CUDA_MAJOR})
      string(REPLACE ":" ";" parts ${stub})
      list(GET parts 0 name)
      list(GET parts 1 soname)
      add_library(stub_${name} SHARED cmake/empty.c)
      set_target_properties(stub_${name} PROPERTIES OUTPUT_NAME ${name}_stub
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/stubs NO_SONAME ON)
      target_link_options(stub_${name} PRIVATE "-Wl,-soname,${soname}")
      target_link_libraries(kestrel_rife_trt PRIVATE stub_${name})
    endforeach()
  else()
    find_package(CUDAToolkit REQUIRED)
    find_library(NVINFER nvinfer HINTS ${TENSORRT_DIR}/lib REQUIRED)
    target_link_libraries(kestrel_rife_trt PRIVATE ${NVINFER} CUDA::cudart)
  endif()
  install(TARGETS kestrel_rife_trt LIBRARY DESTINATION lib/kestrel COMPONENT tensorrt)
endif()

# ---- RIFE on ncnn (Vulkan): a plugin, for GPUs TensorRT does not support ------
# ncnn is linked in statically (build it with -DNCNN_SHARED_LIB=OFF
# -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DNCNN_VULKAN=ON; scripts/build-ncnn.sh),
# and loads the Vulkan driver itself, so the plugin needs nothing else.
if(KESTREL_WITH_NCNN)
  set(NCNN_DIR "" CACHE PATH "ncnn install prefix (with lib/cmake/ncnn)")
  find_package(ncnn CONFIG REQUIRED HINTS ${NCNN_DIR} ${NCNN_DIR}/lib/cmake/ncnn)
  if(NOT NCNN_VULKAN)
    message(FATAL_ERROR "ncnn at ${NCNN_DIR} was built without Vulkan (-DNCNN_VULKAN=ON)")
  endif()
  add_library(kestrel_rife_ncnn MODULE src/interp/flow_ncnn.cpp)
  set_target_properties(kestrel_rife_ncnn PROPERTIES OUTPUT_NAME kestrel-rife-ncnn PREFIX lib)
  target_include_directories(kestrel_rife_ncnn PRIVATE src)
  target_link_libraries(kestrel_rife_ncnn PRIVATE ncnn nlohmann_json::nlohmann_json)
  # Keep ncnn's (and glslang's) symbols inside the plugin.
  target_link_options(kestrel_rife_ncnn PRIVATE "-Wl,--exclude-libs,ALL")
  install(TARGETS kestrel_rife_ncnn LIBRARY DESTINATION lib/kestrel COMPONENT ncnn)
endif()

# ---- installed files ---------------------------------------------------------
set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME kestrel)
foreach(f kestreld.service kestrel-ui.service kestrel-kodi.service kestrel-play kodi/playercorefactory.xml)
  configure_file(packaging/${f}.in ${CMAKE_BINARY_DIR}/packaging/${f} @ONLY)
endforeach()

install(TARGETS kestreld RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(PROGRAMS ${CMAKE_BINARY_DIR}/packaging/kestrel-play DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES ${CMAKE_BINARY_DIR}/packaging/kestreld.service ${CMAKE_BINARY_DIR}/packaging/kestrel-ui.service
        ${CMAKE_BINARY_DIR}/packaging/kestrel-kodi.service
        DESTINATION lib/systemd/system)
# Lets the kestrel group hold a CPU latency limit (core/realtime.hpp).
install(FILES packaging/udev/60-kestrel.rules DESTINATION lib/udev/rules.d)
# The default settings; the first install copies them to /etc/kestrel/kestrel.json,
# which the engine then owns (it saves changes there), so it is not a conffile.
install(FILES config/kestrel.json DESTINATION ${CMAKE_INSTALL_DATADIR}/kestrel)
# Settings for small GPUs (ARM boards): no motion estimation, lighter scaling.
# scripts/install.sh merges them in on 64-bit ARM; docs/install.md, ARM boards.
install(FILES config/light.json DESTINATION ${CMAKE_INSTALL_DATADIR}/kestrel)
install(FILES ${CMAKE_BINARY_DIR}/packaging/kodi/playercorefactory.xml packaging/kodi/sway.conf
        DESTINATION ${CMAKE_INSTALL_DATADIR}/kestrel/kodi)
install(DIRECTORY ui/kestrel_ui DESTINATION ${CMAKE_INSTALL_DATADIR}/kestrel/ui
        PATTERN __pycache__ EXCLUDE)
# Model tools (run with python3; they need PyTorch and a RIFE checkout).
install(DIRECTORY tools/ DESTINATION ${CMAKE_INSTALL_DATADIR}/kestrel/tools PATTERN __pycache__ EXCLUDE)
install(FILES LICENSE LICENSE-EXCEPTION.md README.md docs/install.md docs/kodi.md docs/capture.md docs/realtime.md DESTINATION ${CMAKE_INSTALL_DOCDIR})

include(cmake/Packaging.cmake)

if(KESTREL_BUILD_TESTS)
  enable_testing()
  add_executable(kestrel_tests
    tests/test_main.cpp
    tests/test_color.cpp
    tests/test_log.cpp
    tests/test_peak_tracker.cpp
  tests/test_tone_curve.cpp
    tests/test_look.cpp
    tests/test_bars.cpp
    tests/test_cadence.cpp
    tests/test_placement.cpp
    tests/test_geometry.cpp
    tests/test_subtitles.cpp
    tests/test_projector.cpp
    tests/test_menu.cpp
    tests/test_patterns.cpp
    tests/test_waveform.cpp
    tests/test_calibration.cpp
    tests/test_flow.cpp
    tests/test_cube.cpp
    tests/test_settings.cpp
    tests/test_clock.cpp
    tests/test_realtime.cpp
    tests/test_cpu_work.cpp
    tests/test_v4l2.cpp
    tests/test_kodi.cpp
  )
  target_link_libraries(kestrel_tests PRIVATE kestrel_core)
  set_target_properties(kestrel_tests PROPERTIES ENABLE_EXPORTS ON)
  add_test(NAME kestrel_tests COMMAND kestrel_tests)

  # File playback through the hardware decoder (skips its CUDA cases without a GPU).
  if(KESTREL_WITH_FFMPEG)
    add_executable(kestrel_hwdec_tests tests/test_main.cpp tests/test_hwdec.cpp
      src/io/ffmpeg_source.cpp src/io/pl_libav_impl.c src/io/spdif.cpp)
    target_link_libraries(kestrel_hwdec_tests PRIVATE kestrel_core PkgConfig::LIBAV PkgConfig::PLACEBO)
    target_compile_definitions(kestrel_hwdec_tests PRIVATE KESTREL_WITH_FFMPEG=1
      KESTREL_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/data")
    if(KESTREL_WITH_ALSA)
      target_sources(kestrel_hwdec_tests PRIVATE src/io/audio_alsa.cpp)
      target_link_libraries(kestrel_hwdec_tests PRIVATE PkgConfig::ALSA)
      target_compile_definitions(kestrel_hwdec_tests PRIVATE KESTREL_WITH_ALSA=1)
    endif()
    add_test(NAME kestrel_hwdec_tests COMMAND kestrel_hwdec_tests)
    set_tests_properties(kestrel_hwdec_tests PROPERTIES TIMEOUT 120)
  endif()

  # Stand-in plugins for the plugin loader tests (current and a mismatched ABI).
  foreach(variant "kestrel-fake-flow:" "kestrel-fake-flow-old:FAKE_ABI=999")
    string(REPLACE ":" ";" parts "${variant}")
    list(GET parts 0 name)
    list(LENGTH parts n)
    string(REPLACE "-" "_" tgt ${name})
    add_library(${tgt} MODULE tests/fake_flow_plugin.cpp)
    set_target_properties(${tgt} PROPERTIES OUTPUT_NAME ${name} PREFIX lib)
    target_include_directories(${tgt} PRIVATE src)
    target_link_libraries(${tgt} PRIVATE nlohmann_json::nlohmann_json)
    if(n GREATER 1)
      list(GET parts 1 def)
      if(def)
        target_compile_definitions(${tgt} PRIVATE ${def})
      endif()
    endif()
    add_dependencies(kestrel_tests ${tgt})
  endforeach()
endif()
