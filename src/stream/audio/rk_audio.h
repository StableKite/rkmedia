// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_RK_AUDIO_H_
#define EASYMEDIA_RK_AUDIO_H_

#ifdef AUDIO_ALGORITHM_ENABLE
#include "alsa/alsa_utils.h"
#include "stream.h"

#include <memory>
#include <mutex>

namespace easymedia {

class AudioVqe {
public:
  explicit AudioVqe(bool capture) : capture_(capture) {
    config_.u32VQEMode = VQE_MODE_BUTT;
  }
  bool Configure(const SampleInfo &info, AI_LAYOUT_E layout,
                 const std::map<std::string, std::string> &params);
  int Control(unsigned long request, void *arg);
  size_t Read(Stream &stream, void *buffer, size_t frames);
  bool Write(Stream &stream, const void *buffer, size_t frames);

private:
  struct Session;
  std::shared_ptr<Session> Current();
  bool Accepts(VQE_MODE_E mode) const;
  const bool capture_;
  SampleInfo info_ = {};
  AI_LAYOUT_E layout_ = AI_LAYOUT_NORMAL;
  VQE_CONFIG_S config_ = {};
  std::mutex mutex_;
  std::shared_ptr<Session> session_;
};

} // namespace easymedia
#endif
#endif
