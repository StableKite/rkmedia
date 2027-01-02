#
# Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#

# vi: set noexpandtab syntax=cmake:

cmake_minimum_required(VERSION 3.10 FATAL_ERROR)
message(STATUS "cmake version ${CMAKE_VERSION}")

# Search packages for host system instead of packages for target system in case
# of cross compilation these macro should be defined by toolchain file
if(NOT COMMAND find_host_package)
  macro(find_host_package)
    find_package(${ARGN})
  endmacro()
endif()
if(NOT COMMAND find_host_program)
  macro(find_host_program)
    find_program(${ARGN})
  endmacro()
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

project(easymedia)

# A plain `cmake -S . -B build` is a production build unless explicitly
# overridden by the caller. Multi-config generators select Release at build time.
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()
include(CheckIncludeFiles)
include(CheckFunctionExists)
include(CheckSymbolExists)
include(CheckCXXCompilerFlag)

# ----------------------------------------------------------------------------
# Production build defaults
# ----------------------------------------------------------------------------
option(WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(BUILD_SHARED_LIBS "Build shared libraries instead of static archives" OFF)
option(RKMEDIA_ENABLE_LTO "Enable interprocedural/LTO optimization in Release builds" ON)
option(RKMEDIA_OPTIMIZE_FOR_TARGET "Enable deterministic CPU tuning when a supported target SoC is selected or detected" ON)
set(RKMEDIA_TARGET_SOC "AUTO" CACHE STRING "Target SoC for deterministic CPU tuning: AUTO, GENERIC, RK3588")
set_property(CACHE RKMEDIA_TARGET_SOC PROPERTY STRINGS AUTO GENERIC RK3588)
string(TOUPPER "${RKMEDIA_TARGET_SOC}" RKMEDIA_TARGET_SOC_NORMALIZED)
if(NOT RKMEDIA_TARGET_SOC_NORMALIZED MATCHES "^(AUTO|GENERIC|RK3588)$")
  message(FATAL_ERROR
    "Unsupported RKMEDIA_TARGET_SOC='${RKMEDIA_TARGET_SOC}'. "
    "Use AUTO, GENERIC or RK3588.")
endif()
option(RKMEDIA_NATIVE_OPTIMIZATION "Enable host-specific -march=native tuning for native builds" OFF)
option(RKMEDIA_FULL_BUILD "Enable all RKMedia library features by default" ON)

# The full-build preset is intentionally strict: optional modules are ON, and a
# missing external SDK/dependency must be reported instead of silently producing
# a reduced library. Individual modules can still be disabled explicitly.
option(FILTER "compile: filter" ON)
option(ENCODER "compile: encoder" ON)
option(DECODER "compile: decoder" ON)
option(MUXER "compile: muxer" ON)
option(DEMUXER "compile: demuxer" ON)
option(FLOW "compile: flow" ON)
option(STREAM "compile: stream" ON)
option(RKMPP "compile: rkmpp wrapper" ${RKMEDIA_FULL_BUILD})
option(RKMPP_ENCODER "compile: rkmpp encode wrapper" ${RKMEDIA_FULL_BUILD})
option(RKMPP_DECODER "compile: rkmpp decode wrapper" ${RKMEDIA_FULL_BUILD})
option(RKMPP_ENCODER_OSD "compile: rkmpp encoder osd wrapper" ${RKMEDIA_FULL_BUILD})
option(RKRGA "compile: rkrga wrapper" ${RKMEDIA_FULL_BUILD})
option(RKMEDIA_RGA_EMULATOR "Enable RgaEmulator for supported CPU conversions" OFF)
option(UVC "compile: uvc" ${RKMEDIA_FULL_BUILD})
option(OGG "compile: ogg" ${RKMEDIA_FULL_BUILD})
option(OGGVORBIS "compile: Ogg/Vorbis support" ${RKMEDIA_FULL_BUILD})
option(OGGVORBIS_DEMUXER "compile: ogg vorbis demuxer" ${RKMEDIA_FULL_BUILD})
option(OGGVORBIS_MUXER "compile: ogg vorbis muxer" ${RKMEDIA_FULL_BUILD})
option(VORBIS_ENCODER "compile: libvorbis encoder" ${RKMEDIA_FULL_BUILD})
option(OGG_MUXER "compile: libogg muxer" ${RKMEDIA_FULL_BUILD})
option(FFMPEG "compile: ffmpeg wrapper" ${RKMEDIA_FULL_BUILD})
option(LIVE555 "compile: live555" ${RKMEDIA_FULL_BUILD})
option(LIVE555_SERVER "compile: live555 server" ${RKMEDIA_FULL_BUILD})
option(LIVE555_SERVER_H264 "compile: live555 H.264 server" ${RKMEDIA_FULL_BUILD})
option(LIVE555_SERVER_H265 "compile: live555 H.265 server" ${RKMEDIA_FULL_BUILD})
option(ALSA_PLAYBACK "compile: alsa playback" ${RKMEDIA_FULL_BUILD})
option(ALSA_CAPTURE "compile: alsa capture" ${RKMEDIA_FULL_BUILD})
option(V4L2_OUTPUT "compile: v4l2 output" ${RKMEDIA_FULL_BUILD})
option(V4L2_CAPTURE "compile: v4l2 capture" ${RKMEDIA_FULL_BUILD})
option(DRM_DISPLAY "compile: drm display" ${RKMEDIA_FULL_BUILD})
option(RKGUARD "compile: rkguard wrapper" ${RKMEDIA_FULL_BUILD})
option(ANR "compile: ANR filter" ${RKMEDIA_FULL_BUILD})
option(AEC "compile: AEC filter" ${RKMEDIA_FULL_BUILD})
option(RKNN "compile: legacy rknn wrapper" ${RKMEDIA_FULL_BUILD})
option(ROCKFACE "compile: rockface wrapper" ${RKMEDIA_FULL_BUILD})
option(FACE_RECOGNIZE "compile: face recognition" ${RKMEDIA_FULL_BUILD})
option(ROCKX "compile: rockx wrapper" ${RKMEDIA_FULL_BUILD})
option(USE_RKAIQ "compile: Rockchip AIQ camera integration" ${RKMEDIA_FULL_BUILD})
option(AUDIO_ALGORITHM "compile: Rockchip audio algorithms" ${RKMEDIA_FULL_BUILD})
option(MOVE_DETECTION "compile: move detection" ${RKMEDIA_FULL_BUILD})
option(OCCLUSION_DETECTION "compile: occlusion detection" ${RKMEDIA_FULL_BUILD})

# ----------------------------------------------------------------------------
# set property to classify library kinds
# ----------------------------------------------------------------------------
set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set_property(GLOBAL PROPERTY PREDEFINED_TARGETS_FOLDER "CMakeTargets")

# ----------------------------------------------------------------------------
# Compiler detection
# ----------------------------------------------------------------------------
if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang" AND NOT MSVC)
  set(CLANG true)
endif()
if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
  set(GCC true)
endif()

if(CLANG)
  # Treat Clang like GCC, retaining NaN and infinity checks for parameters.
  set(GCC true)
  add_definitions(-Wall
                  -Wextra
                  -Wshadow
                  -ffast-math
                  -fno-finite-math-only)
elseif(CMAKE_COMPILER_IS_GNUCXX)
  add_definitions(-Wall
                  -Wextra
                  -Wshadow
                  -ffast-math
                  -fno-finite-math-only)
  check_cxx_compiler_flag(-Wno-narrowing GCC_HAS_NO_NARROWING)
  check_cxx_compiler_flag(-mstackrealign GCC_HAS_STACK_REALIGN)
  if(GCC_HAS_STACK_REALIGN)
    add_definitions(-mstackrealign)
  endif()
  execute_process(COMMAND ${CMAKE_CXX_COMPILER} -dumpversion
                  OUTPUT_VARIABLE GCC_VERSION)
endif()

if(WARNINGS_AS_ERRORS)
  if(GCC)
    add_definitions(-Werror)
  elseif(MSVC)
    add_definitions(/WX)
  endif()
endif()

# Resolve target-specific tuning conservatively. AUTO may identify RK3588 only
# for a native AArch64 configure where the running kernel exposes matching
# Device Tree / CPU information. Cross builds deliberately do not infer a SoC
# from CMAKE_SYSTEM_PROCESSOR alone; select RK3588 explicitly in that case.
set(RKMEDIA_EFFECTIVE_TARGET_SOC "GENERIC")
if(RKMEDIA_TARGET_SOC_NORMALIZED STREQUAL "RK3588")
  set(RKMEDIA_EFFECTIVE_TARGET_SOC "RK3588")
elseif(RKMEDIA_TARGET_SOC_NORMALIZED STREQUAL "AUTO" AND
       NOT CMAKE_CROSSCOMPILING AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(_RKMEDIA_NATIVE_RK3588 OFF)

  foreach(_RKMEDIA_DT_COMPAT
      "/proc/device-tree/compatible"
      "/sys/firmware/devicetree/base/compatible")
    if(EXISTS "${_RKMEDIA_DT_COMPAT}")
      file(READ "${_RKMEDIA_DT_COMPAT}" _RKMEDIA_DT_COMPAT_HEX HEX)
      string(TOLOWER "${_RKMEDIA_DT_COMPAT_HEX}" _RKMEDIA_DT_COMPAT_HEX)
      # ASCII hex for "rockchip,rk3588"; this also matches rk3588s compatibles.
      if(_RKMEDIA_DT_COMPAT_HEX MATCHES "726f636b636869702c726b33353838")
        set(_RKMEDIA_NATIVE_RK3588 ON)
      endif()
    endif()
  endforeach()

  if(NOT _RKMEDIA_NATIVE_RK3588)
    foreach(_RKMEDIA_SOC_INFO
        "/proc/device-tree/model"
        "/sys/firmware/devicetree/base/model"
        "/proc/cpuinfo")
      if(EXISTS "${_RKMEDIA_SOC_INFO}")
        file(READ "${_RKMEDIA_SOC_INFO}" _RKMEDIA_SOC_TEXT)
        string(TOLOWER "${_RKMEDIA_SOC_TEXT}" _RKMEDIA_SOC_TEXT)
        if(_RKMEDIA_SOC_TEXT MATCHES "rk3588|orange[ -]?pi[ -]?5")
          set(_RKMEDIA_NATIVE_RK3588 ON)
        endif()
      endif()
    endforeach()
  endif()

  if(_RKMEDIA_NATIVE_RK3588)
    set(RKMEDIA_EFFECTIVE_TARGET_SOC "RK3588")
  endif()
endif()
set(RKMEDIA_EFFECTIVE_TARGET_SOC "${RKMEDIA_EFFECTIVE_TARGET_SOC}" CACHE INTERNAL
    "Resolved RKMedia CPU-tuning target" FORCE)

message(STATUS
  "RKMedia CPU target: requested=${RKMEDIA_TARGET_SOC_NORMALIZED}, "
  "effective=${RKMEDIA_EFFECTIVE_TARGET_SOC}, cross=${CMAKE_CROSSCOMPILING}")

if(RKMEDIA_OPTIMIZE_FOR_TARGET AND RKMEDIA_EFFECTIVE_TARGET_SOC STREQUAL "RK3588")
  if(NOT GCC)
    message(FATAL_ERROR
      "RK3588 target tuning currently requires a GCC/Clang-compatible compiler.")
  endif()
  if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    message(FATAL_ERROR
      "RKMEDIA_TARGET_SOC=RK3588 requires an AArch64 target; "
      "CMAKE_SYSTEM_PROCESSOR='${CMAKE_SYSTEM_PROCESSOR}'.")
  endif()

  check_cxx_compiler_flag("-mcpu=cortex-a76.cortex-a55" RKMEDIA_HAS_RK3588_MCPU)
  if(RKMEDIA_HAS_RK3588_MCPU)
    add_definitions(-mcpu=cortex-a76.cortex-a55)
  else()
    message(FATAL_ERROR
      "RK3588 target tuning was selected, but the compiler rejected "
      "-mcpu=cortex-a76.cortex-a55.")
  endif()
elseif(RKMEDIA_OPTIMIZE_FOR_TARGET AND
       RKMEDIA_TARGET_SOC_NORMALIZED STREQUAL "AUTO" AND
       CMAKE_CROSSCOMPILING AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  message(STATUS
    "Cross AArch64 build left generic: AUTO does not guess the SoC. "
    "Use -DRKMEDIA_TARGET_SOC=RK3588 for an RK3588 cross build.")
endif()

if(RKMEDIA_NATIVE_OPTIMIZATION AND GCC AND NOT CMAKE_CROSSCOMPILING)
  check_cxx_compiler_flag("-march=native" RKMEDIA_HAS_MARCH_NATIVE)
  if(RKMEDIA_HAS_MARCH_NATIVE)
    add_definitions(-march=native)
  endif()
endif()

if(RKMEDIA_ENABLE_LTO AND NOT CMAKE_VERSION VERSION_LESS "3.9")
  include(CheckIPOSupported)
  check_ipo_supported(RESULT RKMEDIA_IPO_SUPPORTED OUTPUT RKMEDIA_IPO_ERROR)
  if(RKMEDIA_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  else()
    message(FATAL_ERROR
      "RKMEDIA_ENABLE_LTO=ON requires working LTO/IPO support, but this "
      "toolchain rejected it: ${RKMEDIA_IPO_ERROR}. "
      "Disable it explicitly with -DRKMEDIA_ENABLE_LTO=OFF for diagnostic builds.")
  endif()
endif()

if(CMAKE_BUILD_TYPE MATCHES "Release")
  set(CMAKE_C_VISIBILITY_PRESET hidden)
  set(CMAKE_CXX_VISIBILITY_PRESET hidden)
endif()

if(WIN32)
  set(CMAKE_CXX_STANDARD 17)
  add_definitions(-DNOMINMAX -D_CRT_SECURE_NO_WARNINGS)
else()
  set(CMAKE_CXX_STANDARD 11)
  add_definitions(-fPIC)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden")
endif()
include_directories(./)

if(USE_RKAIQ)
    find_package(RkAiq REQUIRED)
    include_directories(${RKAIQ_INCLUDE_DIRS})
    add_definitions(-DRKAIQ)
endif()

if(AUDIO_ALGORITHM)
  add_definitions(-DAUDIO_ALGORITHM_ENABLE)
endif()

# ----------------------------------------------------------------------------
# Build options
# ----------------------------------------------------------------------------
find_package(PkgConfig)
include(GNUInstallDirs)


option(SANITIZER_STATIC "compile with sanitizer (static library linker)" OFF)
if(SANITIZER_STATIC)
	add_definitions(-fsanitize=address -static-libasan -g -ggdb -gdwarf -funwind-tables -rdynamic -O0)
	add_definitions(-fno-stack-protector -fno-omit-frame-pointer -fsanitize-recover=address)
	# add_definitions(-fsanitize=undefined)
	link_libraries(libasan.a dl m rt)
endif()

option(SANITIZER_DYNAMIC "compile with sanitizer (dynamic library linker)" OFF)
if(SANITIZER_DYNAMIC)
	# NOTE: copy libasan.so with manual operation
	add_definitions(-fsanitize=address -g -ggdb -gdwarf -funwind-tables -rdynamic -O0)
	add_definitions(-fno-stack-protector -fno-omit-frame-pointer -fsanitize-recover=address)
	# add_definitions(-fsanitize=undefined)
	link_libraries(asan)
endif()

if(NOT WIN32)
  pkg_check_modules(LIBDRM libdrm)
  if(LIBDRM_FOUND)
    add_definitions(-DLIBDRM)
    include_directories(${LIBDRM_INCLUDE_DIRS})
    set(EASY_MEDIA_DEPENDENT_LIBS drm)
  else()
    pkg_check_modules(LIBION libion)
    if(LIBION_FOUND)
      add_definitions(-DLIBION)
      include_directories(${LIBION_INCLUDE_DIRS})
      set(EASY_MEDIA_DEPENDENT_LIBS ion)
    endif()
  endif()
endif()

if (MINILOGGER)
find_package(MiniLogger REQUIRED)
set(EASY_MEDIA_DEPENDENT_LIBS
  ${EASY_MEDIA_DEPENDENT_LIBS} MiniLogger::MiniLogger)
add_definitions(-DRKMEDIA_SUPPORT_MINILOG)
endif()

option(TIMESTAMP_DEBUG "Time-consuming statistics of each stage of MB" OFF)
if (TIMESTAMP_DEBUG)
  add_definitions(-DRKMEDIA_TIMESTAMP_DEBUG)
endif()

option(COMPILES_MINIMEDIA "Enable compiles minimedia" OFF)
include_directories(include/easymedia)
include_directories(include/rkmedia)
add_subdirectory(src)

# Static factories register themselves in translation-unit initializers.
# Keep all of them when linking an in-tree executable, as in the .pc file.
add_library(rkmedia_runtime INTERFACE)
if(BUILD_SHARED_LIBS AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  # In-tree clients use the same runtime and STL layout as the DLL.
  target_compile_options(rkmedia_runtime INTERFACE $<$<COMPILE_LANGUAGE:CXX>:/wd4251>)
endif()
if(NOT BUILD_SHARED_LIBS AND UNIX)
  target_link_libraries(rkmedia_runtime INTERFACE
                        -Wl,--whole-archive easymedia -Wl,--no-whole-archive)
elseif(NOT BUILD_SHARED_LIBS AND MSVC)
  target_link_libraries(rkmedia_runtime INTERFACE easymedia
                        "-WHOLEARCHIVE:\"$<TARGET_FILE:easymedia>\"")
else()
  target_link_libraries(rkmedia_runtime INTERFACE easymedia)
endif()

option(COMPILES_EXAMPLES "Enable compiles examples" OFF)
if(COMPILES_EXAMPLES)
  include(CTest)
  enable_testing()
  add_subdirectory(examples)
endif()

option(COMPILES_UVC_EXAMPLE "Enable compiles uvc example" OFF)

option(RKMEDIA_BUILD_TESTS "Build standalone RKMedia regression tests" OFF)
if(RKMEDIA_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
