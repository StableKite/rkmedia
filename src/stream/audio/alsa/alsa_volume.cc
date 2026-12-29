// Copyright 2020 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "alsa_volume.h"
#include "alsa_utils.h"
#include <cmath>
#include <memory>

enum Operation { GET, SET };
enum Device { CAPTURE_DEV, PLAYBACK_DEV };

static int mixer_control(const char *device, Device direction, Operation op,
                         int &volume) {
  if (op == SET && (volume < 0 || volume > 100))
    return -EINVAL;

  snd_mixer_t *handle;
  int ret = snd_mixer_open(&handle, 0);
  if (ret < 0)
    return ret;
  std::unique_ptr<snd_mixer_t, decltype(&snd_mixer_close)> mixer(
      handle, snd_mixer_close);
  if ((ret = snd_mixer_attach(handle, device)) < 0 ||
      (ret = snd_mixer_selem_register(handle, nullptr, nullptr)) < 0 ||
      (ret = snd_mixer_load(handle)) < 0)
    return ret;

  const bool capture = direction == CAPTURE_DEV;
  auto has_volume = capture ? snd_mixer_selem_has_capture_volume
                            : snd_mixer_selem_has_playback_volume;
  auto elem = snd_mixer_first_elem(handle);
  while (elem && (!snd_mixer_selem_is_active(elem) || !has_volume(elem)))
    elem = snd_mixer_elem_next(elem);
  if (!elem)
    return -ENOENT;

  long low, high;
  auto range = capture ? snd_mixer_selem_get_capture_volume_range
                       : snd_mixer_selem_get_playback_volume_range;
  ret = range(elem, &low, &high);
  if (ret < 0 || high <= low)
    return ret < 0 ? ret : -ERANGE;

  auto present = capture ? snd_mixer_selem_has_capture_channel
                         : snd_mixer_selem_has_playback_channel;
  auto get = capture ? snd_mixer_selem_get_capture_volume
                     : snd_mixer_selem_get_playback_volume;
  auto set = capture ? snd_mixer_selem_set_capture_volume
                     : snd_mixer_selem_set_playback_volume;
  const long double span = static_cast<long double>(high) - low;
  long double total = 0;
  unsigned count = 0;
  for (auto channel : {SND_MIXER_SCHN_FRONT_LEFT, SND_MIXER_SCHN_FRONT_RIGHT}) {
    if (!present(elem, channel))
      continue;
    if (op == GET) {
      long value;
      ret = get(elem, channel, &value);
      if (ret < 0)
        return ret;
      total += static_cast<long double>(value) - low;
    } else {
      const auto value = std::lround(low + volume * span / 100);
      ret = set(elem, channel, value);
      if (ret < 0)
        return ret;
    }
    ++count;
  }
  if (!count)
    return -ENOENT;
  if (op == GET)
    volume = std::lround(100 * total / (span * count));
  return 0;
}

int SetCaptureVolume(std::string card, int volume) {
  return mixer_control(card.c_str(), CAPTURE_DEV, SET, volume);
}

int GetCaptureVolume(std::string card, int &volume) {
  return mixer_control(card.c_str(), CAPTURE_DEV, GET, volume);
}

int SetPlaybackVolume(std::string card, int volume) {
  return mixer_control(card.c_str(), PLAYBACK_DEV, SET, volume);
}

int GetPlaybackVolume(std::string card, int &volume) {
  return mixer_control(card.c_str(), PLAYBACK_DEV, GET, volume);
}
