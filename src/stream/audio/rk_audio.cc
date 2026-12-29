// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "rk_audio.h"

#include "../../rkap_frame.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <RKAP_3A.h>
#include <RKAP_ANR.h>
}

namespace easymedia {

using Params = std::map<std::string, std::string>;

static bool ReadInt(const Params &params, const char *key, int &value) {
  auto it = params.find(key);
  return it == params.end() || ParseInt(it->second, value);
}

static bool ReadFloat(const Params &params, const char *key, float &value) {
  auto it = params.find(key);
  if (it == params.end())
    return true;
  char *end;
  errno = 0;
  value = std::strtof(it->second.c_str(), &end);
  return !errno && std::isfinite(value) && ParsedEntireValue(it->second, end);
}

bool AudioVqe::Accepts(VQE_MODE_E mode) const {
  return capture_ ? mode == VQE_MODE_AI_TALK || mode == VQE_MODE_AI_RECORD
                  : mode == VQE_MODE_AO;
}

bool AudioVqe::Configure(const SampleInfo &info, AI_LAYOUT_E layout,
                         const Params &params) {
  info_ = info;
  layout_ = layout;
  int enabled = 0;
  if (!ReadInt(params, KEY_VQE_ENABLE, enabled))
    return false;
  if (!enabled)
    return true;
  int mode = VQE_MODE_BUTT, mask = 0, rate = 0, frames = 0;
  if (!ReadInt(params, KEY_VQE_MODE, mode) || mode < 0 ||
      mode >= VQE_MODE_BUTT || !Accepts(static_cast<VQE_MODE_E>(mode)) ||
      !ReadInt(params, KEY_VQE_OPEN_MASK, mask) || mask < 0 ||
      !ReadInt(params, KEY_VQE_WORK_SAMPLE_RATE, rate) || rate < 0 ||
      !ReadInt(params, KEY_VQE_FRAME_SAMPLE, frames) || frames < 0)
    return false;
  config_.u32VQEMode = static_cast<VQE_MODE_E>(mode);
  if (mode == VQE_MODE_AI_RECORD) {
    config_.stAiRecordConfig = {};
    auto &record = config_.stAiRecordConfig;
    record.u32OpenMask = mask;
    record.s32WorkSampleRate = rate;
    record.s32FrameSample = frames;
    auto &anr = record.stAnrConfig;
    anr = {0, -30, 0.98f};
    if (!ReadFloat(params, KEY_ANR_POST_ADD_GAIN, anr.fPostAddGain) ||
        !ReadFloat(params, KEY_ANR_GMIN, anr.fGmin) ||
        !ReadFloat(params, KEY_ANR_NOISE_FACTOR, anr.fNoiseFactor))
      return false;
  } else {
    char *file;
    if (mode == VQE_MODE_AI_TALK) {
      auto &talk = config_.stAiTalkConfig;
      talk.u32OpenMask = mask;
      talk.s32WorkSampleRate = rate;
      talk.s32FrameSample = frames;
      file = talk.aParamFilePath;
    } else {
      config_.stAoConfig = {};
      auto &play = config_.stAoConfig;
      play.u32OpenMask = mask;
      play.s32WorkSampleRate = rate;
      play.s32FrameSample = frames;
      file = play.aParamFilePath;
    }
    auto path = params.find(KEY_VQE_PARAM_FILE_PATH);
    if (path != params.end()) {
      if (path->second.size() >= MAX_FILE_PATH_LEN)
        return false;
      memcpy(file, path->second.c_str(), path->second.size() + 1);
    }
  }
  return Control(S_VQE_ENABLE, &enabled) == 0;
}

// A session belongs to one PCM worker. Control may detach it at any time.
// Keep the current session alive through a transfer without holding the
// configuration mutex over a blocking ALSA or RKAP call.
struct AudioVqe::Session {
  static constexpr size_t max_samples = 48000 / 50;
  VQE_CONFIG_S config;
  RKAP_Handle handle = nullptr;
  AI_LAYOUT_E layout;
  size_t channels;
  size_t samples = 0;
  size_t filled = 0;
  size_t available = 0;
  short block[2 * max_samples];
  short mic[max_samples];
  short reference[max_samples];
  short result[max_samples];

  Session(const VQE_CONFIG_S &attr, const SampleInfo &info, AI_LAYOUT_E order)
      : config(attr), layout(order), channels(info.channels) {
    if (info.fmt != SAMPLE_FMT_S16 || channels < 1 || channels > 2)
      return;
    const auto mode = config.u32VQEMode;
    const bool record = mode == VQE_MODE_AI_RECORD;
    const bool talk = mode == VQE_MODE_AI_TALK;
    const unsigned rate = info.sample_rate;
    unsigned work_rate, length;
    char *file = nullptr;
    if (record) {
      if (channels != (layout == AI_LAYOUT_NORMAL ? 1u : 2u))
        return;
      work_rate = config.stAiRecordConfig.s32WorkSampleRate;
      length = config.stAiRecordConfig.s32FrameSample;
    } else {
      if (talk && (channels != 2 || layout == AI_LAYOUT_NORMAL))
        return;
      if (talk) {
        work_rate = config.stAiTalkConfig.s32WorkSampleRate;
        length = config.stAiTalkConfig.s32FrameSample;
        file = config.stAiTalkConfig.aParamFilePath;
      } else {
        work_rate = config.stAoConfig.s32WorkSampleRate;
        length = config.stAoConfig.s32FrameSample;
        file = config.stAoConfig.aParamFilePath;
      }
      if (!memchr(file, 0, MAX_FILE_PATH_LEN))
        return;
    }
    if (work_rate && work_rate != rate)
      return;
    samples = length ? length : rate / 50;
    if (!ValidRkapFrame(rate, samples, record))
      return;

    if (record) {
      const auto &anr = config.stAiRecordConfig.stAnrConfig;
      RKAP_ANR_State state = {};
      state.swSampleRate = rate;
      state.swFrameLen = samples;
      state.fGmin = anr.fGmin;
      state.fPostAddGain = anr.fPostAddGain;
      state.fNoiseFactor = anr.fNoiseFactor;
      handle = RKAP_ANR_Init(&state);
    } else {
      RKAP_AEC_State state = {};
      state.swSampleRate = rate;
      state.swFrameLen = samples;
      state.pathPara = file;
      handle = RKAP_3A_Init(&state, talk ? AEC_TX_TYPE : AEC_RX_TYPE);
    }
  }

  ~Session() {
    if (!handle)
      return;
    if (config.u32VQEMode == VQE_MODE_AI_RECORD)
      RKAP_ANR_Destroy(handle);
    else
      RKAP_3A_Destroy(handle);
  }

  bool Process() {
    const auto mode = config.u32VQEMode;
    short *input = block;
    if (channels == 2) {
      const size_t index = mode != VQE_MODE_AO && layout == AI_LAYOUT_REF_MIC;
      for (size_t i = 0; i < samples; ++i) {
        mic[i] = block[2 * i + index];
        if (mode == VQE_MODE_AI_TALK)
          reference[i] = block[2 * i + 1 - index];
      }
      input = mic;
    }
    int ret = mode == VQE_MODE_AI_RECORD
                  ? RKAP_ANR_Process(handle, input, result)
                  : RKAP_3A_Process(
                        handle, input,
                        mode == VQE_MODE_AI_TALK ? reference : nullptr, result);
    if (ret < 0) {
      errno = EIO;
      return false;
    }
    if (channels == 2) {
      for (size_t i = 0; i < samples; ++i)
        block[2 * i] = block[2 * i + 1] = result[i];
    }
    return true;
  }

  const short *Output() const { return channels == 1 ? result : block; }
};

int AudioVqe::Control(unsigned long request, void *arg) {
  std::lock_guard<std::mutex> guard(mutex_);
  if (!arg)
    return -EINVAL;
  switch (request) {
  case S_VQE_ATTR: {
    if (session_)
      return -EBUSY;
    auto &config = *static_cast<const VQE_CONFIG_S *>(arg);
    if (!Accepts(config.u32VQEMode))
      return -EINVAL;
    config_ = config;
    return 0;
  }
  case G_VQE_ATTR:
    *static_cast<VQE_CONFIG_S *>(arg) = config_;
    return 0;
  case S_VQE_ENABLE: {
    if (!*static_cast<int *>(arg)) {
      session_.reset();
      return 0;
    }
    if (session_)
      return -EBUSY;
    if (!Accepts(config_.u32VQEMode))
      return -EINVAL;
    auto next = std::make_shared<Session>(config_, info_, layout_);
    if (!next->handle)
      return -EINVAL;
    session_ = std::move(next);
    return 0;
  }
  default:
    return -EINVAL;
  }
}

std::shared_ptr<AudioVqe::Session> AudioVqe::Current() {
  std::lock_guard<std::mutex> guard(mutex_);
  return session_;
}

size_t AudioVqe::Read(Stream &stream, void *buffer, size_t frames) {
  const size_t width = GetSampleSize(info_);
  auto session = Current();
  if (!session)
    return stream.Read(buffer, width, frames);

  size_t done = 0;
  auto &s = *session;
  while (done < frames) {
    if (!s.available) {
      s.filled += stream.Read(s.block + s.filled * s.channels, width,
                              s.samples - s.filled);
      if (s.filled < s.samples)
        break;
      s.filled = 0;
      if (!s.Process())
        break;
      s.available = s.samples;
    }
    const size_t take = std::min(frames - done, s.available);
    memcpy(static_cast<uint8_t *>(buffer) + done * width,
           s.Output() + (s.samples - s.available) * s.channels, take * width);
    done += take;
    s.available -= take;
  }
  return done;
}

bool AudioVqe::Write(Stream &stream, const void *buffer, size_t frames) {
  const size_t width = GetSampleSize(info_);
  auto session = Current();
  if (!session)
    return stream.Write(buffer, width, frames) == frames;

  auto &s = *session;
  size_t done = 0;
  while (done < frames) {
    const size_t take = std::min(frames - done, s.samples - s.filled);
    memcpy(s.block + s.filled * s.channels,
           static_cast<const uint8_t *>(buffer) + done * width, take * width);
    done += take;
    s.filled += take;
    if (s.filled == s.samples) {
      s.filled = 0;
      if (!s.Process() ||
          stream.Write(s.Output(), width, s.samples) != s.samples)
        return false;
    }
  }
  return true;
}

} // namespace easymedia
