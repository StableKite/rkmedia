#
# Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#

set(EASY_MEDIA_NN_SOURCE_FILES rknn/rknn_utils.cc)
set(EASY_MEDIA_NN_DEPENDENT_LIBS)
set(EASY_MEDIA_RKNN_INCLUDE_DIRS)
set(EASY_MEDIA_RKNN_COMPILE_DEFINITIONS)

if(RKNN)
  # RK3588 uses RKNN Toolkit2 / librknnrt. Keep a legacy fallback for older
  # Rockchip targets, but never silently disable RKNN when it was requested.
  find_path(RKNN_TOOLKIT2_INCLUDE_DIR
    NAMES rknn_api.h
    PATH_SUFFIXES include rknn)
  find_library(RKNN_TOOLKIT2_LIBRARY NAMES rknnrt)

  if(RKNN_TOOLKIT2_INCLUDE_DIR AND RKNN_TOOLKIT2_LIBRARY)
    message(STATUS "RKNN: using Toolkit2 API (${RKNN_TOOLKIT2_LIBRARY})")
    list(APPEND EASY_MEDIA_RKNN_INCLUDE_DIRS ${RKNN_TOOLKIT2_INCLUDE_DIR})
    list(APPEND EASY_MEDIA_RKNN_COMPILE_DEFINITIONS -DRKMEDIA_RKNN_TOOLKIT2=1)
    list(APPEND EASY_MEDIA_NN_DEPENDENT_LIBS ${RKNN_TOOLKIT2_LIBRARY})
  else()
    find_path(RKNN_LEGACY_INCLUDE_DIR
      NAMES rknn/rknn_runtime.h rknn_runtime.h)
    find_library(RKNN_LEGACY_LIBRARY NAMES rknn_runtime)
    if(RKNN_LEGACY_INCLUDE_DIR AND RKNN_LEGACY_LIBRARY)
      message(STATUS "RKNN: using legacy runtime API (${RKNN_LEGACY_LIBRARY})")
      list(APPEND EASY_MEDIA_RKNN_INCLUDE_DIRS ${RKNN_LEGACY_INCLUDE_DIR})
      list(APPEND EASY_MEDIA_NN_DEPENDENT_LIBS ${RKNN_LEGACY_LIBRARY})
    else()
      message(FATAL_ERROR
        "RKNN enabled but neither Toolkit2 (rknn_api.h + librknnrt) nor "
        "legacy RKNN (rknn_runtime.h + librknn_runtime) development files were found")
    endif()
  endif()

  list(APPEND EASY_MEDIA_NN_SOURCE_FILES rknn/rknn.cc)
endif()

if(ROCKFACE)
  list(APPEND EASY_MEDIA_NN_SOURCE_FILES
       rknn/nn_result_input.cc
       rknn/face_capture.cc
       rknn/draw_filter.cc
       rknn/rockface_detect.cc
       rknn/rockface_evaluate.cc
       rknn/rockface_bodydetect.cc)
  list(APPEND EASY_MEDIA_NN_DEPENDENT_LIBS rknn_api rockface)

  option(FACE_RECOGNIZE "compile: face recognize" ${RKMEDIA_FULL_BUILD})
  if(FACE_RECOGNIZE)
    list(APPEND EASY_MEDIA_NN_SOURCE_FILES
         rknn/rockface_recognition.cc
         rknn/rockface_db_manager.cc)
    list(APPEND EASY_MEDIA_NN_DEPENDENT_LIBS sqlite3)
  endif()
endif()

if(ROCKX)
  set(EASY_MEDIA_ROCKX_SOURCE_FILES rknn/rockx_filter.cc
                                    rknn/nn_result_input.cc
                                    rknn/draw_filter.cc)
  set(EASY_MEDIA_SOURCE_FILES ${EASY_MEDIA_SOURCE_FILES}
                              ${EASY_MEDIA_ROCKX_SOURCE_FILES})
endif()

set(EASY_MEDIA_SOURCE_FILES ${EASY_MEDIA_SOURCE_FILES}
                            ${EASY_MEDIA_NN_SOURCE_FILES} PARENT_SCOPE)
set(EASY_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS}
                              ${EASY_MEDIA_NN_DEPENDENT_LIBS} PARENT_SCOPE)
set(EASY_MEDIA_RKNN_INCLUDE_DIRS ${EASY_MEDIA_RKNN_INCLUDE_DIRS} PARENT_SCOPE)
set(EASY_MEDIA_RKNN_COMPILE_DEFINITIONS
    ${EASY_MEDIA_RKNN_COMPILE_DEFINITIONS} PARENT_SCOPE)
