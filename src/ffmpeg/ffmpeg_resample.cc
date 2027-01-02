// Copyright 2020 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "buffer.h"
#include "filter.h"
#include "../parse_number.h"
#include <assert.h>
#include <inttypes.h>
#include <mutex>
extern "C" {
#define __STDC_CONSTANT_MACROS
#include <libavutil/avassert.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/timestamp.h>
#include <libswresample/swresample.h>
}
#include "ffmpeg_utils.h"

#define DEBUG_FILE 0
#if DEBUG_FILE
#include <fstream>
#endif

namespace easymedia {

class ResampleFilter : public Filter {
public:
  ResampleFilter(const char *param);
  virtual ~ResampleFilter();
  static const char *GetFilterName() { return "ffmpeg_resample"; }
  virtual int Process(std::shared_ptr<MediaBuffer> input,
                      std::shared_ptr<MediaBuffer> &output) override;

private:
  int Resample(std::shared_ptr<SampleBuffer> src, SampleInfo dst_info,
               std::shared_ptr<SampleBuffer> &dst);
  int channels;
  int sample_rate;
  SampleFormat format;
  SwrContext *swr_ctx;
  std::mutex mutex;
  SampleInfo source{};

#if DEBUG_FILE
  std::ofstream infile;
  std::ofstream outfile;
#endif
};

ResampleFilter::ResampleFilter(const char *param)
    : channels(0), sample_rate(0), format(SAMPLE_FMT_NONE), swr_ctx(nullptr) {
  std::string s_format;
  std::string s_channels;
  std::string s_sample_rate;
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_SAMPLE_FMT, s_format));
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_CHANNELS, s_channels));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_SAMPLE_RATE, s_sample_rate));
  parse_media_param_match(param, params, req_list);
  if (!ParseInt(s_channels, channels) || !ParseInt(s_sample_rate, sample_rate)) {
    SetError(-EINVAL);
    return;
  }
  if (!s_format.empty())
    format = StringToSampleFmt(s_format.c_str());
  if (sample_rate <= 0 || channels <= 0 || channels > NUM_DATA_POINTERS ||
      SampleFmtToAVSamFmt(format) == AV_SAMPLE_FMT_NONE)
    SetError(-EINVAL);
}

ResampleFilter::~ResampleFilter() {
  if (swr_ctx) {
    swr_free(&swr_ctx);
  }
}

int ResampleFilter::Process(std::shared_ptr<MediaBuffer> input,
                            std::shared_ptr<MediaBuffer> &output) {
  if (!input || !output || input->GetType() != Type::Audio ||
      input->GetSampleFormat() == SAMPLE_FMT_NONE)
    return -EINVAL;

  auto src = std::static_pointer_cast<easymedia::SampleBuffer>(input);
  std::shared_ptr<SampleBuffer> dst;
  SampleInfo dst_info = {format, channels, sample_rate, 0};
  int ret = Resample(src, dst_info, dst);
  if (ret < 0)
    return ret;
  output = dst;
  return 0;
}

int ResampleFilter::Resample(std::shared_ptr<SampleBuffer> src,
                             SampleInfo dst_info,
                             std::shared_ptr<SampleBuffer> &dst) {
  SampleInfo src_info = src->GetSampleInfo();
  if (src_info.nb_samples <= 0 || !SampleInfoIsValid(src_info) ||
      src_info.channels > NUM_DATA_POINTERS || dst_info.channels > NUM_DATA_POINTERS ||
      !src->GetPtr())
    return -EINVAL;
  int ret = 0;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  AVChannelLayout src_ch_layout = {};
  AVChannelLayout dst_ch_layout = {};
#else
  int64_t src_ch_layout;
  int64_t dst_ch_layout;
#endif
  int src_linesize = 0;
  int dst_linesize = 0;

  int src_nb_channels = src_info.channels;
  AVSampleFormat src_sample_fmt = SampleFmtToAVSamFmt(src_info.fmt);
  int src_sample_rate = src_info.sample_rate;
  int src_nb_samples = src_info.nb_samples;
  int required = av_samples_get_buffer_size(nullptr, src_nb_channels,
                                            src_nb_samples, src_sample_fmt, 1);
  if (required <= 0 || static_cast<size_t>(required) > src->GetValidSize() ||
      src->GetValidSize() > src->GetSize())
    return -EINVAL;
  std::lock_guard<std::mutex> guard(mutex);
  // Delay lines and plane layout belong to a single input format.
  if (swr_ctx && (source.fmt != src_info.fmt ||
                  source.channels != src_nb_channels ||
                  source.sample_rate != src_sample_rate))
    swr_free(&swr_ctx);
  if (src_info.fmt == format && src_nb_channels == channels &&
      src_sample_rate == sample_rate) {
    dst = src;
    return 0;
  }
  uint8_t *src_data[NUM_DATA_POINTERS] = {NULL};

  int dst_nb_channels = dst_info.channels;
  AVSampleFormat dst_sample_fmt = SampleFmtToAVSamFmt(dst_info.fmt);
  int dst_sample_rate = dst_info.sample_rate;
  int dst_nb_samples = 0;
  uint8_t *dst_data[NUM_DATA_POINTERS] = {NULL};

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  av_channel_layout_default(&src_ch_layout, src_nb_channels);
  av_channel_layout_default(&dst_ch_layout, dst_nb_channels);
  if (!av_channel_layout_check(&src_ch_layout) ||
      !av_channel_layout_check(&dst_ch_layout)) {
    av_channel_layout_uninit(&src_ch_layout);
    av_channel_layout_uninit(&dst_ch_layout);
    RKMEDIA_LOGI("swr_alloc don't support channels %d, %d\n", src_nb_channels,
                 dst_nb_channels);
    return -1;
  }
#else
  src_ch_layout = av_get_default_channel_layout(src_nb_channels);
  dst_ch_layout = av_get_default_channel_layout(dst_nb_channels);
  if (src_ch_layout == 0 || dst_ch_layout == 0) {
    RKMEDIA_LOGI("swr_alloc don't support channels %d, %d\n", src_nb_channels,
                 dst_nb_channels);
    return -1;
  }
#endif

  if (!swr_ctx) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
    ret = swr_alloc_set_opts2(&swr_ctx, &dst_ch_layout, dst_sample_fmt,
                              dst_sample_rate, &src_ch_layout, src_sample_fmt,
                              src_sample_rate, 0, NULL);
    if (ret < 0 || !swr_ctx) {
      av_channel_layout_uninit(&src_ch_layout);
      av_channel_layout_uninit(&dst_ch_layout);
      RKMEDIA_LOGI("swr_alloc_set_opts2 error: %d\n", ret);
      return ret < 0 ? ret : -1;
    }
#else
    swr_ctx = swr_alloc();
    if (!swr_ctx) {
      RKMEDIA_LOGI("swr_alloc error \n");
      return -1;
    }
    /* set options */
    av_opt_set_int(swr_ctx, "in_channel_layout", src_ch_layout, 0);
    av_opt_set_int(swr_ctx, "in_sample_rate", src_sample_rate, 0);
    av_opt_set_sample_fmt(swr_ctx, "in_sample_fmt", src_sample_fmt, 0);

    av_opt_set_int(swr_ctx, "out_channel_layout", dst_ch_layout, 0);
    av_opt_set_int(swr_ctx, "out_sample_rate", dst_sample_rate, 0);
    av_opt_set_sample_fmt(swr_ctx, "out_sample_fmt",
                          (AVSampleFormat)dst_sample_fmt, 0);
#endif
    ret = swr_init(swr_ctx);
    if (ret < 0) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
      av_channel_layout_uninit(&src_ch_layout);
      av_channel_layout_uninit(&dst_ch_layout);
#endif
      RKMEDIA_LOGI("swr_init error: %d\n", ret);
      swr_free(&swr_ctx);
      return ret;
    }
    source = src_info;
#if DEBUG_FILE
    static int id = 0;
    id++;
    std::string file_in =
        std::string("/tmp/in") + std::to_string(id) + std::string(".pcm");
    std::string file_out =
        std::string("/tmp/out") + std::to_string(id) + std::string(".pcm");
    infile.open(file_in.c_str(),
                std::ios::out | std::ios::trunc | std::ios::binary);
    outfile.open(file_out.c_str(),
                 std::ios::out | std::ios::trunc | std::ios::binary);
    assert(infile.is_open() && outfile.is_open());
    RKMEDIA_LOGI("Resample channels %d,%d,%d -> %d,%d,%d \n",
                 src_nb_channels, src_sample_rate, src_sample_fmt,
                 dst_nb_channels, dst_sample_rate, dst_sample_fmt);
#endif
  }
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
  av_channel_layout_uninit(&src_ch_layout);
  av_channel_layout_uninit(&dst_ch_layout);
#endif

  int64_t inpts =
      av_rescale(src->GetUSTimeStamp(),
                 (int64_t)src_sample_rate * dst_sample_rate, AV_TIME_BASE);
  int64_t outpts = swr_next_pts(swr_ctx, inpts);
  outpts = av_rescale_rnd(outpts, 1, src_sample_rate,
                          static_cast<AVRounding>(AV_ROUND_NEAR_INF |
                                                  AV_ROUND_PASS_MINMAX));

  const int64_t delay = swr_get_delay(swr_ctx, src_sample_rate);
  if (delay < 0 || delay > INT64_MAX - src_nb_samples)
    return -EOVERFLOW;
  const int64_t capacity = av_rescale_rnd(delay + src_nb_samples,
                                          dst_sample_rate, src_sample_rate,
                                          AV_ROUND_UP);
  if (capacity <= 0 || capacity > INT_MAX)
    return -EOVERFLOW;
  dst_nb_samples = static_cast<int>(capacity);

  int size = av_samples_get_buffer_size(NULL, dst_nb_channels, dst_nb_samples,
                                        dst_sample_fmt, 1);
  if (size < 0)
    return size;

  dst = std::make_shared<easymedia::SampleBuffer>(MediaBuffer::Alloc2(size),
                                                  dst_info);
  if (!dst || !dst->GetPtr()) {
    RKMEDIA_LOGI("Alloc audio frame buffer failed:%d!\n", size);
    return -1;
  }
  if (av_samples_fill_arrays(dst_data, &dst_linesize,
                             static_cast<uint8_t *>(dst->GetPtr()), dst_nb_channels,
                             dst_nb_samples, dst_sample_fmt, 1) < 0 ||
      av_samples_fill_arrays(src_data, &src_linesize,
                             static_cast<uint8_t *>(src->GetPtr()), src_nb_channels,
                             src_nb_samples, src_sample_fmt, 1) < 0)
    return -EINVAL;
  ret = swr_convert(swr_ctx, dst_data, dst_nb_samples,
                    (const uint8_t **)src_data, src_nb_samples);
  if (ret <= 0) {
    RKMEDIA_LOGI("swr_convert error \n");
    return -1;
  }

  int resampled_data_size = av_samples_get_buffer_size(
      &dst_linesize, dst_nb_channels, ret, (AVSampleFormat)dst_sample_fmt, 1);
  if (resampled_data_size <= 0) {
    RKMEDIA_LOGI("av_samples_get_buffer_size error \n");
    return -1;
  }
  dst->SetSamples(ret);
  dst->SetValidSize(resampled_data_size);
  dst->SetUSTimeStamp(av_rescale(outpts, AV_TIME_BASE, dst_sample_rate));

#if DEBUG_FILE
  infile.write((const char *)src->GetPtr(), src->GetValidSize());
  outfile.write((const char *)dst->GetPtr(), dst->GetValidSize());
  RKMEDIA_LOGI("diff pts: %" PRId64 "us\n",
               dst->GetUSTimeStamp() - src->GetUSTimeStamp());
  RKMEDIA_LOGI("%d -> %d\n", src_nb_samples, ret);
#endif
  return resampled_data_size;
}

DEFINE_COMMON_FILTER_FACTORY(ResampleFilter)
const char *FACTORY(ResampleFilter)::ExpectedInputDataType() {
  return AUDIO_PCM;
}

const char *FACTORY(ResampleFilter)::OutPutDataType() { return AUDIO_PCM; }
} // namespace easymedia
