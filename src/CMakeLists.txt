#
# Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#

aux_source_directory(. EASY_MEDIA_SOURCE_FILES)

if(COMPILES_MINIMEDIA)
  aux_source_directory(. MINI_MEDIA_SOURCE_FILES)
  # Both libraries compile the same buffer allocator and logging code.
  # Capture their dependencies before adding EasyMedia-only backends.
  set(MINI_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS})
endif()

# ----------------------------------------------------------------------------
# Start module definition
# ----------------------------------------------------------------------------

# RGA headers are also consumed by the MPP encoder OSD path, so make the
# pkg-config include directory visible at this parent scope whenever RKRGA is
# enabled. The rkrga subdirectory reuses the same variables.
if(RKMEDIA_RGA_EMULATOR)
  find_package(RgaEmulator CONFIG REQUIRED)
  add_definitions(-DRKMEDIA_RGA_EMULATOR=1)
endif()

if(RKRGA)
  add_definitions(-DRKMEDIA_RKRGA_ENABLED=1)
  pkg_check_modules(ROCKCHIP_RGA REQUIRED librga)
  include_directories(${ROCKCHIP_RGA_INCLUDE_DIRS})

  # Modern librga exposes IM2D next to the deprecated RockchipRga API.  Keep
  # legacy compatibility, but enable an IM2D fallback when the installed SDK
  # provides it (current RK3588 userspace does).
  include(CheckCXXSourceCompiles)
  set(_rkmedia_saved_required_includes "${CMAKE_REQUIRED_INCLUDES}")
  set(CMAKE_REQUIRED_INCLUDES ${ROCKCHIP_RGA_INCLUDE_DIRS})
  # librga 1.10.x im2d headers use NULL in C++ default arguments without
  # including <cstddef> themselves, so probe them the same way production
  # translation units include them instead of using CheckIncludeFileCXX.
  check_cxx_source_compiles([=[
#include <cstddef>
#include <type_traits>
#include <im2d.h>
using import_fd_sig = rga_buffer_handle_t (*)(int, int);
using import_va_sig = rga_buffer_handle_t (*)(void *, int);
using wrap_handle_sig = rga_buffer_t (*)(rga_buffer_handle_t, int, int, int);
static_assert(std::is_same<
              decltype(static_cast<import_fd_sig>(&importbuffer_fd)),
              import_fd_sig>::value,
              "importbuffer_fd(fd,size) API missing");
static_assert(std::is_same<
              decltype(static_cast<import_va_sig>(&importbuffer_virtualaddr)),
              import_va_sig>::value,
              "importbuffer_virtualaddr(ptr,size) API missing");
static_assert(std::is_same<
              decltype(static_cast<wrap_handle_sig>(&wrapbuffer_handle)),
              wrap_handle_sig>::value,
              "wrapbuffer_handle API missing");
int main() { return 0; }
]=] RKMEDIA_RGA_HAS_IM2D_HANDLE_API)
  set(CMAKE_REQUIRED_INCLUDES "${_rkmedia_saved_required_includes}")
  if(RKMEDIA_RGA_HAS_IM2D_HANDLE_API)
    add_definitions(-DRKMEDIA_RGA_HAS_IM2D=1)
  endif()
endif()

option(RKMPP "compile: rkmpp wrapper" ${RKMEDIA_FULL_BUILD})
option(RKMPP_ENCODER_OSD "compile: rkmpp encoder osd wrapper" ${RKMEDIA_FULL_BUILD})
if(RKMPP)
  pkg_check_modules(ROCKCHIP_MPP REQUIRED rockchip_mpp)
  include_directories(rkmpp)

  set(RKMEDIA_MPP_INCLUDE_DIRS)
  foreach(_rkmedia_mpp_inc ${ROCKCHIP_MPP_INCLUDE_DIRS})
    if(EXISTS "${_rkmedia_mpp_inc}/rockchip/rk_mpi.h")
      list(APPEND RKMEDIA_MPP_INCLUDE_DIRS "${_rkmedia_mpp_inc}/rockchip")
    else()
      list(APPEND RKMEDIA_MPP_INCLUDE_DIRS "${_rkmedia_mpp_inc}")
    endif()
  endforeach()
  include_directories(${RKMEDIA_MPP_INCLUDE_DIRS})

  # KEY_MV_LIST was a private legacy smart-RC metadata key and is absent from
  # current MPP 1.3.x headers. Detect it at configure time; do not substitute
  # KEY_MOTION_INFO because that key has different output-side semantics.
  include(CheckCXXSourceCompiles)
  set(_rkmedia_saved_required_includes "${CMAKE_REQUIRED_INCLUDES}")
  set(CMAKE_REQUIRED_INCLUDES ${RKMEDIA_MPP_INCLUDE_DIRS})
  check_cxx_source_compiles(
    "#include <rk_mpi.h>
int main() { MppMetaKey k = KEY_MV_LIST; (void)k; return 0; }"
    RKMEDIA_MPP_HAS_KEY_MV_LIST)
  if(RKMPP_ENCODER)
    check_cxx_source_compiles(
      "#include <rk_mpi.h>
int main() { MppMetaKey k = KEY_MOTION_INFO; (void)k; return 0; }"
      RKMEDIA_MPP_HAS_MOTION_INFO)
    if(RKMEDIA_MPP_HAS_MOTION_INFO)
      add_definitions(-DRKMEDIA_MPP_HAS_MOTION_INFO=1)
    endif()
    check_cxx_source_compiles(
      "#include <rk_mpi.h>
int main() { MppEncROICfg2 cfg = {}; cfg.roi_qp_en = 1;
  MppMetaKey key = KEY_ROI_DATA2; (void)key; (void)cfg; return 0; }"
      RKMEDIA_MPP_HAS_ROI2)
    if(RKMEDIA_MPP_HAS_ROI2)
      add_definitions(-DRKMEDIA_MPP_HAS_ROI2=1)
    endif()
  endif()
  if(RKMPP_DECODER)
    check_cxx_source_compiles(
      "#include <rk_mpi.h>
#include <rk_mpp_cfg.h>
int main() { MpiCmd cmd = MPP_DEC_GET_BACKEND;
  RK_U32 id = MPP_DEC_BACKEND_FULLVPU; (void)cmd; (void)id; return 0; }"
      RKMEDIA_MPP_HAS_DEC_BACKEND)
    if(RKMEDIA_MPP_HAS_DEC_BACKEND)
      add_definitions(-DRKMEDIA_MPP_HAS_DEC_BACKEND=1)
    endif()
  endif()
  set(CMAKE_REQUIRED_INCLUDES "${_rkmedia_saved_required_includes}")
  if(RKMEDIA_MPP_HAS_KEY_MV_LIST)
    add_definitions(-DRKMEDIA_MPP_HAS_KEY_MV_LIST=1)
  else()
    message(STATUS
      "rockchip_mpp does not expose legacy KEY_MV_LIST; RKMedia keeps "
      "encoding support without the obsolete smart-RC MV-list hint.")
  endif()

  if(NOT ROCKCHIP_MPP_LINK_LIBRARIES)
    set(ROCKCHIP_MPP_LINK_LIBRARIES ${ROCKCHIP_MPP_LIBRARIES})
  endif()
  set(EASY_MEDIA_DEPENDENT_LIBS
    ${EASY_MEDIA_DEPENDENT_LIBS} ${ROCKCHIP_MPP_LINK_LIBRARIES})

  if (RKMPP_ENCODER)
    if (RKMPP_ENCODER_OSD)
      add_definitions(-DMPP_SUPPORT_HW_OSD)
    endif()
    if(RKRGA)
      add_definitions(-DRGA_OSD_ENABLE)
    endif()
  endif()

  add_subdirectory(rkmpp)

  option(UVC "compile: uvc" ${RKMEDIA_FULL_BUILD})
  if(UVC)
     add_subdirectory(uvc)
  endif()

endif()

option(OGG "compile: ogg" ${RKMEDIA_FULL_BUILD})
if(OGG)
  add_subdirectory(ogg)
endif()

if(FFMPEG)
add_subdirectory(ffmpeg)
endif()

option(LIVE555 "compile: live555" ${RKMEDIA_FULL_BUILD})
if(LIVE555)
  if(LIVE555_SERVER)
    if(LIVE555_SERVER_H264)
      add_definitions(-DLIVE555_SERVER_H264)
    endif()
    if(LIVE555_SERVER_H265)
      add_definitions(-DLIVE555_SERVER_H265)
    endif()
  endif()
  find_package(LiveMedia REQUIRED)
  include_directories(${LIVEMEDIA_INCLUDE_DIRS})
  add_subdirectory(live555)
endif()

option(FLOW "compile: flow" ON)
if(FLOW)
  add_subdirectory(flow)
  if(NOT WIN32)
    set(EASY_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS} pthread)
    if(COMPILES_MINIMEDIA)
      set(MINI_MEDIA_DEPENDENT_LIBS ${MINI_MEDIA_DEPENDENT_LIBS} pthread)
    endif()
  endif()
endif()

option(STREAM "compile: stream" ON)
if(STREAM)
  add_subdirectory(stream)
endif()

# V4L2 overlays, VI user pictures and MPP OSD also use RGA when the
# optional filter collection is disabled.
if(RKRGA OR RKMEDIA_RGA_EMULATOR)
  add_subdirectory(rkrga)
endif()

if(FILTER)
  add_subdirectory(guard)
  add_subdirectory(filter)
  add_subdirectory(rknn)
  if(EASY_MEDIA_RKNN_INCLUDE_DIRS)
    include_directories(${EASY_MEDIA_RKNN_INCLUDE_DIRS})
  endif()
  if(EASY_MEDIA_RKNN_COMPILE_DEFINITIONS)
    add_definitions(${EASY_MEDIA_RKNN_COMPILE_DEFINITIONS})
  endif()
endif()

add_subdirectory(c_api)

if(MOVE_DETECTION)
add_definitions(-DRK_MOVE_DETECTION)
set(EASY_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS} md_share)
endif()

if(OCCLUSION_DETECTION)
set(EASY_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS} od_share)
endif()

if(ROCKFACE)
    add_definitions(-DUSE_ROCKFACE)
endif()

if(ROCKX)
  add_definitions(-DUSE_ROCKX)
  include_directories(${ROCKX_HEADER_DIR})
  set(EASY_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS} rockx)
endif()

set(LIBRARY_VERSION 1.0.1)
set(LIBRARY_NAME easymedia)

add_library(${LIBRARY_NAME} ${EASY_MEDIA_SOURCE_FILES})
function(rkmedia_configure_dll target)
  if(WIN32 AND BUILD_SHARED_LIBS)
    target_compile_definitions(${target} PRIVATE EASYMEDIA_BUILD_DLL
                               INTERFACE EASYMEDIA_USE_DLL)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
      # The existing C++ ABI includes STL members. The DLL and its C++
      # clients must use the same MSVC runtime and iterator debug level.
      target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/wd4251>)
    endif()
  endif()
endfunction()
rkmedia_configure_dll(${LIBRARY_NAME})
if(RKMPP AND RKMPP_DECODER)
  target_compile_definitions(${LIBRARY_NAME} PRIVATE RKMEDIA_MPP_DECODER_ENABLED)
endif()
if(FFMPEG AND RKMEDIA_AV_INCLUDE_DIRS)
  target_include_directories(${LIBRARY_NAME} SYSTEM PRIVATE ${RKMEDIA_AV_INCLUDE_DIRS})
endif()
file(GLOB EASY_MEDIA_RELEASE_HEADERS ${CMAKE_SOURCE_DIR}/include/${LIBRARY_NAME}/*.h
                                     ${CMAKE_SOURCE_DIR}/include/rkmedia/*.h)
set_target_properties(${LIBRARY_NAME}
                      PROPERTIES PUBLIC_HEADER "${EASY_MEDIA_RELEASE_HEADERS}")
set_target_properties(${LIBRARY_NAME} PROPERTIES VERSION ${LIBRARY_VERSION})
set_target_properties(${LIBRARY_NAME} PROPERTIES SOVERSION 1)

if(COMPILES_MINIMEDIA)
  set(MINI_LIBRARY_NAME minimedia)
  add_library(${MINI_LIBRARY_NAME} ${MINI_MEDIA_SOURCE_FILES})
  rkmedia_configure_dll(${MINI_LIBRARY_NAME})
  file(GLOB MINI_MEDIA_RELEASE_HEADERS ${CMAKE_SOURCE_DIR}/include/rkmedia/*.h)
  set_target_properties(${MINI_LIBRARY_NAME}
                      PROPERTIES PUBLIC_HEADER "${MINI_MEDIA_RELEASE_HEADERS}")
endif()

if(SANITIZER)
  add_definitions(-fsanitize=address -static-libasan -g)
  target_link_libraries(${LIBRARY_NAME} libasan.a)
endif()

if(USE_RKAIQ)
  set(EASY_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS} RkAiq::RkAiq)
  if(COMPILES_MINIMEDIA)
    set(MINI_MEDIA_DEPENDENT_LIBS ${MINI_MEDIA_DEPENDENT_LIBS} RkAiq::RkAiq)
  endif()
endif()

if(EASY_MEDIA_COMPILE_DEFINITIONS)
  add_definitions(${EASY_MEDIA_COMPILE_DEFINITIONS})
endif()

if(EASY_MEDIA_DEPENDENT_LIBS)
  target_link_libraries(${LIBRARY_NAME} ${EASY_MEDIA_DEPENDENT_LIBS})
endif()

if(MINI_MEDIA_DEPENDENT_LIBS)
  target_link_libraries(${MINI_LIBRARY_NAME} ${MINI_MEDIA_DEPENDENT_LIBS})
endif()

if(RKMEDIA_RGA_EMULATOR)
  target_link_libraries(${LIBRARY_NAME} RgaEmulator::rga_emulator)
  if(COMPILES_MINIMEDIA)
    target_link_libraries(${MINI_LIBRARY_NAME} RgaEmulator::rga_emulator)
  endif()
endif()

# cmake-format: off
# message(headers: "${EASY_MEDIA_RELEASE_HEADERS}")
# message(files: "${EASY_MEDIA_SOURCE_FILES}")
# message(definitions: "${EASY_MEDIA_COMPILE_DEFINITIONS}")
# message(libs: "${EASY_MEDIA_DEPENDENT_LIBS}")
# cmake-format: on

install(TARGETS ${LIBRARY_NAME}
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        PUBLIC_HEADER DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/easymedia")

# Static registrars need the entire archive, followed by its dependencies.
# Strip build-time SDK paths so the installed .pc also works in a sysroot.
if(WIN32 AND BUILD_SHARED_LIBS)
  set(RKMEDIA_PC_DEFINITIONS " -DEASYMEDIA_USE_DLL")
endif()
function(rkmedia_pc_libs output name)
  set(libs "-l${name}")
  if(NOT BUILD_SHARED_LIBS AND MSVC)
    string(APPEND libs " -WHOLEARCHIVE:${name}.lib")
  elseif(NOT BUILD_SHARED_LIBS AND UNIX)
    set(libs "-Wl,--whole-archive -l${name} -Wl,--no-whole-archive")
    foreach(dep IN LISTS ARGN)
      if(TARGET "${dep}")
        get_target_property(location "${dep}" IMPORTED_LOCATION)
        if(NOT location)
          get_target_property(location "${dep}" IMPORTED_LIBNAME)
        endif()
        set(dep "${location}")
      endif()
      if(IS_ABSOLUTE "${dep}")
        get_filename_component(dep "${dep}" NAME)
        string(REGEX REPLACE "^lib(.*)[.](so([.][0-9]+)*|a)$" "\\1" dep "${dep}")
      endif()
      if(dep AND NOT dep MATCHES "^-")
        set(dep "-l${dep}")
      endif()
      if(dep)
        string(APPEND libs " ${dep}")
      endif()
    endforeach()
  endif()
  if(RKMEDIA_RGA_EMULATOR AND NOT BUILD_SHARED_LIBS)
    string(APPEND libs " -lrga_emulator -lrga_emulator_fast")
  endif()
  if(NOT BUILD_SHARED_LIBS AND UNIX)
    string(APPEND libs " -lstdc++ -lm")
  endif()
  set(${output} "${libs}" PARENT_SCOPE)
endfunction()
rkmedia_pc_libs(RKMEDIA_PC_EASYMEDIA_LIBS ${LIBRARY_NAME} ${EASY_MEDIA_DEPENDENT_LIBS})
file(RELATIVE_PATH RKMEDIA_PC_TO_PREFIX
     "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig" "${CMAKE_INSTALL_PREFIX}")
configure_file("libeasymedia.pc.cmake" "libeasymedia.pc" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/libeasymedia.pc"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")

if(COMPILES_MINIMEDIA)
  install(TARGETS ${MINI_LIBRARY_NAME}
          RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
          ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
          LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
          PUBLIC_HEADER DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/easymedia")
  rkmedia_pc_libs(RKMEDIA_PC_MINIMEDIA_LIBS ${MINI_LIBRARY_NAME} ${MINI_MEDIA_DEPENDENT_LIBS})
  configure_file("libminimedia.pc.cmake" "libminimedia.pc" @ONLY)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/libminimedia.pc"
          DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
endif()
