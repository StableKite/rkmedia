#
# Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#

# vi: set noexpandtab syntax=cmake:

set(ffmpeg_modules libavformat>=58.20.100 libavcodec libavutil)
if(FILTER)
  list(INSERT ffmpeg_modules 2 libswresample)
endif()
pkg_check_modules(RKMEDIA_AV REQUIRED ${ffmpeg_modules})
set(RKMEDIA_AV_INCLUDE_DIRS ${RKMEDIA_AV_INCLUDE_DIRS} PARENT_SCOPE)
set(EASY_MEDIA_FFMPEG_SOURCE_FILES ffmpeg/ffmpeg_utils.cc)
if(MUXER)
  set(EASY_MEDIA_FFMPEG_SOURCE_FILES ${EASY_MEDIA_FFMPEG_SOURCE_FILES}
                                     ffmpeg/ffmpeg_muxer.cc)
endif()
if(ENCODER)
  set(EASY_MEDIA_FFMPEG_SOURCE_FILES ${EASY_MEDIA_FFMPEG_SOURCE_FILES}
                                     ffmpeg/ffmpeg_aud_encoder.cc)
  set(EASY_MEDIA_FFMPEG_SOURCE_FILES ${EASY_MEDIA_FFMPEG_SOURCE_FILES}
                                     ffmpeg/ffmpeg_vid_encoder.cc)
endif()

if(DECODER)
  set(EASY_MEDIA_FFMPEG_SOURCE_FILES ${EASY_MEDIA_FFMPEG_SOURCE_FILES}
                                     ffmpeg/ffmpeg_aud_decoder.cc)
  set(EASY_MEDIA_FFMPEG_SOURCE_FILES ${EASY_MEDIA_FFMPEG_SOURCE_FILES}
                                     ffmpeg/ffmpeg_vid_decoder.cc)
endif()

if(FILTER)
  set(EASY_MEDIA_FFMPEG_SOURCE_FILES ${EASY_MEDIA_FFMPEG_SOURCE_FILES}
                                     ffmpeg/ffmpeg_resample.cc
                                     ffmpeg/ffmpeg_audio_fifo.cc)
endif()

set(EASY_MEDIA_SOURCE_FILES ${EASY_MEDIA_SOURCE_FILES}
                            ${EASY_MEDIA_FFMPEG_SOURCE_FILES} PARENT_SCOPE)
set(EASY_MEDIA_DEPENDENT_LIBS
    ${EASY_MEDIA_DEPENDENT_LIBS}
    ${RKMEDIA_AV_LINK_LIBRARIES}
    PARENT_SCOPE)
