// Copyright 2020 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "buffer.h"
#include "filter.h"
#include <assert.h>
#include <inttypes.h>
extern "C" {
#define __STDC_CONSTANT_MACROS
#include <libavutil/audio_fifo.h>
}
#include "ffmpeg_utils.h"

#define DEBUG_FILE 0
#if DEBUG_FILE
#include <fstream>
#endif

namespace easymedia {
class AudioFifo : public Filter {
public:
  AudioFifo(const char *param);
  virtual ~AudioFifo();
  static const char *GetFilterName() { return "ffmpeg_audio_fifo"; }
  virtual int SendInput(std::shared_ptr<MediaBuffer> input _UNUSED);
  virtual std::shared_ptr<MediaBuffer> FetchOutput();

private:
  int channels;
  int sample_rate;
  SampleFormat format;
  int nb_samples;
  AVAudioFifo *fifo;
  int64_t in_timestamp; // timebase 1/AV_TIME_BASE
  int64_t in_pts;       // timebase 1/samplerate
  int64_t out_pts;      // timebase 1/samplerate

#if DEBUG_FILE
  std::ofstream infile;
  std::ofstream outfile;
#endif
};

AudioFifo::AudioFifo(const char *param)
    : channels(0), sample_rate(0), format(SAMPLE_FMT_NONE), nb_samples(0),
      fifo(nullptr), in_timestamp(0), in_pts(0), out_pts(0) {
  std::string s_format;
  std::string s_channels;
  std::string s_sample_rate;
  std::string s_nb_samples;
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_SAMPLE_FMT, s_format));
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_CHANNELS, s_channels));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_SAMPLE_RATE, s_sample_rate));
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_FRAMES, s_nb_samples));
  parse_media_param_match(param, params, req_list);
  if (!s_channels.empty())
    channels = std::atoi(s_channels.c_str());
  if (!s_sample_rate.empty())
    sample_rate = std::atoi(s_sample_rate.c_str());
  if (!s_format.empty())
    format = StringToSampleFmt(s_format.c_str());
  if (!s_nb_samples.empty())
    nb_samples = std::atoi(s_nb_samples.c_str());

  SampleInfo info = {format, channels, sample_rate, nb_samples};
  if (!SampleInfoIsValid(info) || nb_samples <= 0 ||
      channels > NUM_DATA_POINTERS || SampleFmtToAVSamFmt(format) == AV_SAMPLE_FMT_NONE) {
    SetError(-EINVAL);
    return;
  }
  fifo = av_audio_fifo_alloc(SampleFmtToAVSamFmt(format), channels, 1);
  if (!fifo) {
    SetError(-ENOMEM);
    return;
  }

#if DEBUG_FILE
  static int id = 0;
  id++;
  std::string file_in =
      std::string("/tmp/fifo_in") + std::to_string(id) + std::string(".pcm");
  std::string file_out =
      std::string("/tmp/fifo_out") + std::to_string(id) + std::string(".pcm");
  infile.open(file_in.c_str(),
              std::ios::out | std::ios::trunc | std::ios::binary);
  outfile.open(file_out.c_str(),
               std::ios::out | std::ios::trunc | std::ios::binary);
  assert(infile.is_open() && outfile.is_open());
#endif
}

AudioFifo::~AudioFifo() {
  if (fifo)
    av_audio_fifo_free(fifo);

#if DEBUG_FILE
  infile.close();
  outfile.close();
#endif
}

int AudioFifo::SendInput(std::shared_ptr<MediaBuffer> input _UNUSED) {
  int src_linesize = 0;
  uint8_t *src_data[NUM_DATA_POINTERS] = {NULL};

  if (!input || input->GetType() != Type::Audio || !input->IsValid())
    return -EINVAL;

  auto in = std::static_pointer_cast<easymedia::SampleBuffer>(input);
  SampleInfo src_info = in->GetSampleInfo();
  if (src_info.fmt != format || src_info.channels != channels ||
      src_info.sample_rate != sample_rate) {
    RKMEDIA_LOGI("check sample info failed\n");
    return -1;
  }

  const int samples = in->GetSamples();
  const auto fmt = SampleFmtToAVSamFmt(format);
  const int bytes = av_samples_get_buffer_size(nullptr, channels, samples, fmt, 1);
  if (bytes <= 0 || !in->GetPtr() ||
      static_cast<size_t>(bytes) > in->GetValidSize() ||
      static_cast<size_t>(bytes) > in->GetSize())
    return -EINVAL;
  if (av_samples_fill_arrays(src_data, &src_linesize,
                             static_cast<const uint8_t *>(in->GetPtr()),
                             channels, samples, fmt, 1) < 0)
    return -EINVAL;
  // av_audio_fifo_write grows the FIFO when the current allocation is full.
  if (av_audio_fifo_write(fifo, (void **)src_data, samples) != samples)
    return -EIO;
  in_timestamp = in->GetUSTimeStamp();
  in_pts += samples;

#if DEBUG_FILE
  infile.write((const char *)in->GetPtr(), in->GetValidSize());
#endif
  return 0;
}

std::shared_ptr<MediaBuffer> AudioFifo::FetchOutput() {
  int linesize = 0;
  uint8_t *dst_data[NUM_DATA_POINTERS] = {NULL};

  if (av_audio_fifo_size(fifo) >= nb_samples) {
    const int dst_nb_samples = nb_samples;
    int size = av_samples_get_buffer_size(NULL, channels, dst_nb_samples,
                                          SampleFmtToAVSamFmt(format), 1);
    if (size <= 0)
      return nullptr;

    SampleInfo dst_info = {format, channels, sample_rate, dst_nb_samples};
    auto dst = std::make_shared<easymedia::SampleBuffer>(
        MediaBuffer::Alloc2(size), dst_info);
    if (!dst->GetPtr())
      return nullptr;

    av_samples_fill_arrays(dst_data, &linesize, (const uint8_t *)dst->GetPtr(),
                           channels, dst_nb_samples,
                           SampleFmtToAVSamFmt(format), 1);

    if (av_audio_fifo_read(fifo, (void **)dst_data, dst_nb_samples) <
        dst_nb_samples) {
      RKMEDIA_LOGI("Could not read data from FIFO\n");
      return NULL;
    }
    out_pts += dst_nb_samples;

    dst->SetSamples(dst_nb_samples);
    dst->SetUSTimeStamp(
        in_timestamp + av_rescale(out_pts - in_pts, AV_TIME_BASE, sample_rate));

#if DEBUG_FILE
    outfile.write((const char *)dst->GetPtr(), dst->GetValidSize());
    RKMEDIA_LOGI("diff pts: %" PRId64 "us\n",
                 dst->GetUSTimeStamp() - in_timestamp);
#endif
    return dst;
  }
  return NULL;
}

DEFINE_COMMON_FILTER_FACTORY(AudioFifo)
const char *FACTORY(AudioFifo)::ExpectedInputDataType() { return AUDIO_PCM; }

const char *FACTORY(AudioFifo)::OutPutDataType() { return AUDIO_PCM; }
} // namespace easymedia
