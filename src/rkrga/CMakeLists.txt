#
# Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#

# vi: set noexpandtab syntax=cmake:

option(RKRGA "compile: rkrga wrapper" ${RKMEDIA_FULL_BUILD})
if(RKRGA)
  # The parent probes IM2D with this same pkg-config package. Keep its
  # resolved paths, since -lrga alone can select a different system SDK.
  set(rga_link ${ROCKCHIP_RGA_LINK_LIBRARIES})
  if(NOT rga_link)
    set(rga_link ${ROCKCHIP_RGA_LIBRARIES})
  endif()
  list(APPEND rga_link ${ROCKCHIP_RGA_LDFLAGS_OTHER})

  set(EASY_MEDIA_RKRGA_SOURCE_FILES rkrga/rga.cc)
  set(EASY_MEDIA_SOURCE_FILES ${EASY_MEDIA_SOURCE_FILES}
                              ${EASY_MEDIA_RKRGA_SOURCE_FILES} PARENT_SCOPE)
  set(EASY_MEDIA_DEPENDENT_LIBS ${EASY_MEDIA_DEPENDENT_LIBS}
                                ${rga_link} PARENT_SCOPE)

  # cmake-format: off
  # option(RKRGA_TEST "compile: rkrga wrapper test" ON)
  # if (RKRGA_TEST)
  # add_subdirectory(test)
  # endif()
  # cmake-format: on

  if(COMPILES_MINIMEDIA)
    set(MINI_MEDIA_RKRGA_SOURCE_FILES rkrga/rga.cc)
    set(MINI_MEDIA_SOURCE_FILES ${MINI_MEDIA_SOURCE_FILES}
                                ${MINI_MEDIA_RKRGA_SOURCE_FILES} PARENT_SCOPE)
    set(MINI_MEDIA_DEPENDENT_LIBS ${MINI_MEDIA_DEPENDENT_LIBS}
                                  ${rga_link} PARENT_SCOPE)
  endif()
endif()
