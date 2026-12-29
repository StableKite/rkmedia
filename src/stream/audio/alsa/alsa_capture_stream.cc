// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "stream.h"

#include <atomic>
#include <climits>
#include <new>

#include "../rk_audio.h"
#include "alsa_utils.h"
#include "alsa_volume.h"
#include "buffer.h"
#include "media_type.h"
#include "utils.h"

namespace easymedia {

class AlsaCaptureStream : public Stream {
public:
  AlsaCaptureStream(const char *param);
  virtual ~AlsaCaptureStream();
  static const char *GetStreamName() { return "alsa_capture_stream"; }
  virtual std::shared_ptr<MediaBuffer> Read();
  virtual size_t Read(void *ptr, size_t size, size_t nmemb) final;
  virtual int Seek(int64_t offset _UNUSED, int whence _UNUSED) final {
    return -1;
  }
  virtual long Tell() final { return -1; }
  virtual size_t Write(const void *ptr _UNUSED, size_t size _UNUSED,
                       size_t nmemb _UNUSED) final {
    return 0;
  }
  virtual int Open() final;
  virtual int Close() final;
  virtual int IoCtrl(unsigned long int request, ...) final;

private:
  std::unique_ptr<void *[]> planes;
  std::atomic<bool> stopped{false};
  SampleInfo alsa_sample_info = {};   // for capture
  SampleInfo output_sample_info = {}; // for output
  std::string device;
  snd_pcm_t *alsa_handle;
  size_t frame_size;
  int64_t buffer_time;
  int64_t time_remainder = 0;
  AI_LAYOUT_E layout;

#ifdef AUDIO_ALGORITHM_ENABLE
  AudioVqe vqe{true};
#endif
};

AlsaCaptureStream::AlsaCaptureStream(const char *param)
    : alsa_handle(NULL), frame_size(0), buffer_time(-1),
      layout(AI_LAYOUT_NORMAL) {
  std::map<std::string, std::string> params;
  if (!ParseAlsaParams(param, params, device, output_sample_info, layout))
    return;
  alsa_sample_info = output_sample_info;
  if (layout != AI_LAYOUT_NORMAL) {
    if (output_sample_info.channels > 2)
      return;
    alsa_sample_info.channels = 2;
  }
  frame_size = GetSampleSize(alsa_sample_info);
  if (!frame_size || frame_size > INT_MAX ||
      static_cast<size_t>(alsa_sample_info.nb_samples) > INT_MAX / frame_size)
    return;
#ifdef AUDIO_ALGORITHM_ENABLE
  if (!vqe.Configure(alsa_sample_info, layout, params))
    return;
#endif
  SetReadable(true);
}

AlsaCaptureStream::~AlsaCaptureStream() {
  if (alsa_handle)
    AlsaCaptureStream::Close();
}

size_t AlsaCaptureStream::Read(void *ptr, size_t size, size_t nmemb) {
  if (stopped)
    return 0;
  return TransferPcm(alsa_handle, true, ptr, size, nmemb, frame_size,
                     alsa_sample_info.channels, planes.get());
}

std::shared_ptr<MediaBuffer> AlsaCaptureStream::Read() {
  if (stopped || !alsa_sample_info.nb_samples)
    return nullptr;
  const auto capacity = frame_size * alsa_sample_info.nb_samples;
  auto storage = MediaBuffer::Alloc2(capacity);
  if (!storage.GetPtr())
    return nullptr;
  auto bytes = static_cast<uint8_t *>(storage.GetPtr());
  if (buffer_time == -1) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
      return nullptr;
    buffer_time = now.tv_sec * 1000000LL + now.tv_nsec / 1000;
  }

#ifdef AUDIO_ALGORITHM_ENABLE
  const auto frames = vqe.Read(*this, bytes, alsa_sample_info.nb_samples);
#else
  const auto frames = Read(bytes, frame_size, alsa_sample_info.nb_samples);
#endif
  if (!frames)
    return nullptr;

  if (layout != AI_LAYOUT_NORMAL && output_sample_info.channels == 1) {
    const auto width = frame_size / 2;
    const bool right = layout == AI_LAYOUT_REF_MIC;
    if (planes) {
      if (right)
        memmove(bytes, bytes + frames * width, frames * width);
    } else {
      for (size_t i = 0; i < frames; ++i)
        memmove(bytes + i * width, bytes + (2 * i + right) * width, width);
    }
    storage.SetSize(capacity / 2);
  }

  auto result = std::make_shared<SampleBuffer>(storage, output_sample_info);
  result->SetSamples(static_cast<int>(frames));
  result->SetUSTimeStamp(buffer_time);
  // Carry fractional microseconds across buffers, including short reads.
  time_remainder += static_cast<int64_t>(frames) * 1000000;
  buffer_time += time_remainder / alsa_sample_info.sample_rate;
  time_remainder %= alsa_sample_info.sample_rate;
  return result;
}

int AlsaCaptureStream::Open() {
  snd_pcm_t *pcm_handle = NULL;
  snd_pcm_hw_params_t *hwparams;
  if (!Readable())
    return -1;
  snd_pcm_hw_params_alloca(&hwparams);
  int status;
  pcm_handle = AlsaCommonOpenSetHwParams(device.c_str(), SND_PCM_STREAM_CAPTURE,
                                         0, alsa_sample_info, hwparams);
  if (!pcm_handle)
    goto err;
  if ((status = snd_pcm_hw_params(pcm_handle, hwparams)) < 0) {
    RKMEDIA_LOGI("cannot set parameters (%s)\n", snd_strerror(status));
    goto err;
  }
#ifndef NDEBUG
  /* This is useful for debugging */
  do {
    unsigned int periods = 0;
    snd_pcm_uframes_t period_size = 0;
    snd_pcm_uframes_t bufsize = 0;
    snd_pcm_hw_params_get_periods(hwparams, &periods, NULL);
    snd_pcm_hw_params_get_period_size(hwparams, &period_size, NULL);
    snd_pcm_hw_params_get_buffer_size(hwparams, &bufsize);
    RKMEDIA_LOGI("ALSA: period size = %ld, periods = %u, buffer size = %lu\n",
                 period_size, periods, bufsize);
  } while (0);
#endif
  if ((status = snd_pcm_prepare(pcm_handle)) < 0) {
    RKMEDIA_LOGI("cannot prepare audio interface for use (%s)\n",
                 snd_strerror(status));
    goto err;
  }
  if (snd_pcm_frames_to_bytes(pcm_handle, 1) !=
      static_cast<ssize_t>(frame_size))
    goto err;
  if (!SampleFormatToInterleaved(alsa_sample_info.fmt)) {
    planes.reset(new (std::nothrow) void *[alsa_sample_info.channels]);
    if (!planes)
      goto err;
  }
  alsa_handle = pcm_handle;
  return 0;

err:
  if (pcm_handle)
    snd_pcm_close(pcm_handle);
  return -1;
}

int AlsaCaptureStream::Close() {
  if (alsa_handle) {
    if (!stopped.exchange(true))
      snd_pcm_drop(alsa_handle);
    snd_pcm_close(alsa_handle);
    alsa_handle = NULL;
    RKMEDIA_LOGI("audio capture close done\n");
    return 0;
  }
  return -1;
}

int AlsaCaptureStream::IoCtrl(unsigned long int request, ...) {
  va_list vl;
  va_start(vl, request);
  void *arg = va_arg(vl, void *);
  va_end(vl);
  if (!arg)
    return -1;
  int ret = 0;
  switch (request) {
  case S_STREAM_OFF:
    return stopped.exchange(true) ? 0 : snd_pcm_drop(alsa_handle);
  case S_ALSA_VOLUME:
    ret = SetCaptureVolume(device, *((int *)arg));
    break;
  case G_ALSA_VOLUME:
    ret = GetCaptureVolume(device, *static_cast<int *>(arg));
    break;
#ifdef AUDIO_ALGORITHM_ENABLE
  case S_VQE_ENABLE:
  case S_VQE_ATTR:
  case G_VQE_ATTR:
    return vqe.Control(request, arg);
#endif
  default:
    ret = -1;
    break;
  }
  return ret;
}

DEFINE_STREAM_FACTORY(AlsaCaptureStream, Stream)

const char *FACTORY(AlsaCaptureStream)::ExpectedInputDataType() {
  return nullptr;
}

const char *FACTORY(AlsaCaptureStream)::OutPutDataType() { return ALSA_PCM; }

} // namespace easymedia
