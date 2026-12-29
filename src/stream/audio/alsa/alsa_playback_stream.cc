// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "stream.h"

#include <algorithm>
#include <climits>
#include <new>

#include "../rk_audio.h"
#include "alsa_utils.h"
#include "alsa_volume.h"
#include "buffer.h"
#include "media_type.h"
#include "utils.h"

namespace easymedia {

class AlsaPlayBackStream : public Stream {
public:
  static const int kStartDelays;
  static const int kPresetFrames;
  static const int kPresetSampleRate;
  static const int kPresetMinBufferSize;
  AlsaPlayBackStream(const char *param);
  virtual ~AlsaPlayBackStream();
  static const char *GetStreamName() { return "alsa_playback_stream"; }
  virtual size_t Read(void *ptr _UNUSED, size_t size _UNUSED,
                      size_t nmemb _UNUSED) final {
    return 0;
  }
  virtual int Seek(int64_t offset _UNUSED, int whence _UNUSED) final {
    return -1;
  }
  virtual long Tell() final { return -1; }
  virtual size_t Write(const void *ptr, size_t size, size_t nmemb) final;
  virtual bool Write(std::shared_ptr<MediaBuffer>);
  virtual int Open() final;
  virtual int Close() final;
  virtual int IoCtrl(unsigned long int request, ...) final;

private:
  std::unique_ptr<void *[]> planes;
  SampleInfo sample_info = {};
  std::string device;
  snd_pcm_t *alsa_handle;
  size_t frame_size;
  AI_LAYOUT_E layout = AI_LAYOUT_NORMAL;

#ifdef AUDIO_ALGORITHM_ENABLE
  bool bVqeEnable;
  VQE_CONFIG_S stVqeConfig;
  AUDIO_VQE_S *pstVqeHandle;
#endif
};

const int AlsaPlayBackStream::kStartDelays = 2; // number delays of periods
const int AlsaPlayBackStream::kPresetFrames = 1024;
const int AlsaPlayBackStream::kPresetSampleRate =
    48000; // the same to asound.conf
const int AlsaPlayBackStream::kPresetMinBufferSize = 8192;
AlsaPlayBackStream::AlsaPlayBackStream(const char *param)
    : alsa_handle(NULL), frame_size(0)
#ifdef AUDIO_ALGORITHM_ENABLE
      ,
      bVqeEnable(false), pstVqeHandle(NULL)
#endif
{
  std::map<std::string, std::string> params;
  if (!ParseAlsaParams(param, params, device, sample_info, layout))
    return;
  frame_size = GetSampleSize(sample_info);
  SetWriteable(true);

#ifdef AUDIO_ALGORITHM_ENABLE
  memset(&stVqeConfig, 0, sizeof(stVqeConfig));
  stVqeConfig.u32VQEMode = VQE_MODE_BUTT;
#endif
}

AlsaPlayBackStream::~AlsaPlayBackStream() {
  if (alsa_handle)
    AlsaPlayBackStream::Close();
}

size_t AlsaPlayBackStream::Write(const void *ptr, size_t size, size_t nmemb) {
  return TransferPcm(alsa_handle, false, const_cast<void *>(ptr), size, nmemb,
                     frame_size, sample_info.channels, planes.get());
}

bool AlsaPlayBackStream::Write(std::shared_ptr<MediaBuffer> mb) {
  if (!mb || !mb->GetPtr() || !mb->IsValid() ||
      mb->GetValidSize() > mb->GetSize() || mb->GetValidSize() % frame_size)
    return false;
  const auto bytes = mb->GetValidSize();
#ifdef AUDIO_ALGORITHM_ENABLE
  if (pstVqeHandle && !bVqeEnable) {
    RK_AUDIO_VQE_Deinit(pstVqeHandle);
    pstVqeHandle = nullptr;
  }
  if (pstVqeHandle &&
      (bytes > INT_MAX ||
       RK_AUDIO_VQE_Handle(pstVqeHandle, mb->GetPtr(), bytes) < 0))
    return false;
#endif
  return Write(mb->GetPtr(), 1, bytes) == bytes;
}

static int ApplyHardwareParams(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                               snd_pcm_uframes_t period,
                               snd_pcm_uframes_t buffer,
                               snd_pcm_uframes_t &actual_period) {
  snd_pcm_hw_params_t *candidate;
  snd_pcm_hw_params_alloca(&candidate);
  snd_pcm_hw_params_copy(candidate, params);
  if (period) {
    if (snd_pcm_hw_params_set_period_size_near(pcm, candidate, &period,
                                               nullptr) < 0 ||
        !period)
      return -1;
    auto periods = static_cast<unsigned>(1 + (buffer - 1) / period);
    if (snd_pcm_hw_params_set_periods_near(pcm, candidate, &periods, nullptr) <
        0)
      return -1;
  } else if (snd_pcm_hw_params_set_buffer_size_near(pcm, candidate, &buffer) <
             0) {
    return -1;
  }
  if (snd_pcm_hw_params(pcm, candidate) < 0 ||
      snd_pcm_hw_params_get_period_size(candidate, &actual_period, nullptr) <
          0 ||
      !actual_period)
    return -1;
  return 0;
}

int AlsaPlayBackStream::Open() {
  if (!Writeable())
    return -1;
  const unsigned scaled = static_cast<uint64_t>(sample_info.sample_rate) *
                          kPresetFrames / kPresetSampleRate;
  const unsigned preset =
      std::min<unsigned>(kPresetFrames, 1u << MATH_LOG2(scaled));
  const unsigned frames = std::max<unsigned>(sample_info.nb_samples, preset);
  if (frame_size > UINT_MAX / frames)
    return -1;
  // Retain the large buffer needed by the RV1108 dmixer configuration.
  const unsigned buffer =
      std::max<unsigned>(kPresetMinBufferSize, frames * frame_size);
  snd_pcm_t *pcm_handle;
  snd_pcm_hw_params_t *hwparams;
  snd_pcm_sw_params_t *swparams;
  snd_pcm_uframes_t period_size = 0;
  snd_pcm_hw_params_alloca(&hwparams);
  snd_pcm_sw_params_alloca(&swparams);
  int status;
  pcm_handle = AlsaCommonOpenSetHwParams(
      device.c_str(), SND_PCM_STREAM_PLAYBACK, 0, sample_info, hwparams);
  if (!pcm_handle)
    return -1;
  if (ApplyHardwareParams(pcm_handle, hwparams, frames, buffer, period_size) <
          0 &&
      ApplyHardwareParams(pcm_handle, hwparams, 0, buffer, period_size) < 0)
    goto err;

  if (!SampleFormatToInterleaved(sample_info.fmt)) {
    planes.reset(new (std::nothrow) void *[sample_info.channels]);
    if (!planes)
      goto err;
  }
  status = snd_pcm_sw_params_current(pcm_handle, swparams);
  if (status < 0) {
    RKMEDIA_LOGI("Couldn't get alsa software config: %s\n",
                 snd_strerror(status));
    goto err;
  }
  status = snd_pcm_sw_params_set_avail_min(pcm_handle, swparams, period_size);
  if (status < 0) {
    RKMEDIA_LOGI("Couldn't set minimum available period_size <%d>: %s\n",
                 (int)period_size, snd_strerror(status));
    goto err;
  }
  if (period_size > ULONG_MAX / kStartDelays)
    goto err;
  status = snd_pcm_sw_params_set_start_threshold(pcm_handle, swparams,
                                                 period_size * kStartDelays);
  if (status < 0) {
    RKMEDIA_LOGI("Unable to set start threshold mode for playback: %s\n",
                 snd_strerror(status));
    goto err;
  }
  status = snd_pcm_sw_params(pcm_handle, swparams);
  if (status < 0) {
    RKMEDIA_LOGI("Couldn't set software audio parameters: %s\n",
                 snd_strerror(status));
    goto err;
  }
  alsa_handle = pcm_handle;
  return 0;

err:
  snd_pcm_close(pcm_handle);
  return -1;
}

int AlsaPlayBackStream::Close() {
  if (alsa_handle) {
    snd_pcm_drop(alsa_handle);
    snd_pcm_close(alsa_handle);
    alsa_handle = NULL;
    RKMEDIA_LOGI("audio playback close done\n");
    return 0;
  }
  return -1;
}

int AlsaPlayBackStream::IoCtrl(unsigned long int request, ...) {
  va_list vl;
  va_start(vl, request);
  void *arg = va_arg(vl, void *);
  va_end(vl);
  if (!arg)
    return -1;
  int ret = 0;
  switch (request) {
  case S_ALSA_VOLUME:
    ret = SetPlaybackVolume(device, *((int *)arg));
    break;
  case G_ALSA_VOLUME:
    ret = GetPlaybackVolume(device, *static_cast<int *>(arg));
    break;
#ifdef AUDIO_ALGORITHM_ENABLE
  case S_VQE_ENABLE:
    bVqeEnable = *((int *)arg);
    if (bVqeEnable) {
      if (pstVqeHandle) {
        RKMEDIA_LOGI("already enabled\n");
        return -1;
      }
      if (stVqeConfig.u32VQEMode != VQE_MODE_AO) {
        RKMEDIA_LOGI("wrong u32VQEMode\n");
        return -1;
      }
      pstVqeHandle = RK_AUDIO_VQE_Init(sample_info, layout, &stVqeConfig);
      if (!pstVqeHandle)
        return -1;
    }
    break;
  case S_VQE_ATTR:
    if (bVqeEnable) {
      RKMEDIA_LOGI(
          "bVqeEnable already enable, please disable it before set attr");
      return -1;
    }
    stVqeConfig = *((VQE_CONFIG_S *)arg);
    break;
  case G_VQE_ATTR:
    *((VQE_CONFIG_S *)arg) = stVqeConfig;
    break;
#endif
  default:
    ret = -1;
    break;
  }
  return ret;
}

DEFINE_STREAM_FACTORY(AlsaPlayBackStream, Stream)

const char *FACTORY(AlsaPlayBackStream)::ExpectedInputDataType() {
  return ALSA_PCM;
}

const char *FACTORY(AlsaPlayBackStream)::OutPutDataType() { return nullptr; }

} // namespace easymedia
