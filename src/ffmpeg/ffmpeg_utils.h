// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_FFMPEG_UTILS_H_
#define EASYMEDIA_FFMPEG_UTILS_H_

extern "C" {
#define __STDC_CONSTANT_MACROS
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/version.h>
#include <libavutil/common.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
}

#include "image.h"
#include "media_type.h"
#include "sound.h"

namespace easymedia {

static inline int FFmpegCodecChannels(const AVCodecContext *ctx) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  return ctx ? ctx->ch_layout.nb_channels : 0;
#else
  return ctx ? ctx->channels : 0;
#endif
}

static inline int FFmpegFrameChannels(const AVFrame *frame) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  return frame ? frame->ch_layout.nb_channels : 0;
#else
  return frame ? frame->channels : 0;
#endif
}

static inline int FFmpegCodecParametersChannels(const AVCodecParameters *par) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  return par ? par->ch_layout.nb_channels : 0;
#else
  return par ? par->channels : 0;
#endif
}

static inline bool FFmpegSetCodecChannels(AVCodecContext *ctx, int channels) {
  if (!ctx || channels <= 0)
    return false;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  av_channel_layout_uninit(&ctx->ch_layout);
  av_channel_layout_default(&ctx->ch_layout, channels);
  return av_channel_layout_check(&ctx->ch_layout) != 0;
#else
  ctx->channels = channels;
  ctx->channel_layout = av_get_default_channel_layout(channels);
  return ctx->channel_layout != 0;
#endif
}

static inline bool FFmpegSetFrameChannels(AVFrame *frame, int channels) {
  if (!frame || channels <= 0)
    return false;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  av_channel_layout_uninit(&frame->ch_layout);
  av_channel_layout_default(&frame->ch_layout, channels);
  return av_channel_layout_check(&frame->ch_layout) != 0;
#else
  frame->channels = channels;
  frame->channel_layout = av_get_default_channel_layout(channels);
  return frame->channel_layout != 0;
#endif
}

static inline bool FFmpegSetCodecParametersChannels(AVCodecParameters *par,
                                                     int channels) {
  if (!par || channels <= 0)
    return false;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  av_channel_layout_uninit(&par->ch_layout);
  av_channel_layout_default(&par->ch_layout, channels);
  return av_channel_layout_check(&par->ch_layout) != 0;
#else
  par->channels = channels;
  par->channel_layout = av_get_default_channel_layout(channels);
  return par->channel_layout != 0;
#endif
}


enum AVPixelFormat PixFmtToAVPixFmt(PixelFormat fmt);
PixelFormat AVPixFmtToPixFmt(AVPixelFormat fmt);

enum AVCodecID SampleFmtToAVCodecID(SampleFormat fmt);
enum AVSampleFormat SampleFmtToAVSamFmt(SampleFormat sfmt);

enum AVCodecID CodecTypeToAVCodecID(CodecType fmt);

void PrintAVError(int err, const char *log, const char *mark);

} // namespace easymedia

#endif // #ifndef EASYMEDIA_FFMPEG_UTILS_H_
