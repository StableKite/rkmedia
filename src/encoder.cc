// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "encoder.h"

namespace easymedia {

#define VIDEO_ENC_CHANGE_MAX 50

DEFINE_REFLECTOR(Encoder)

// request should equal codec_name
DEFINE_FACTORY_COMMON_PARSE(Encoder)

bool Encoder::InitConfig(const MediaConfig &cfg) {
  Codec::SetConfig(cfg);
  return true;
}

void VideoEncoder::RequestChange(uint32_t change,
                                 std::shared_ptr<ParameterBuffer> value) {
  if (!value && change == kForceIdrFrame)
    value = std::make_shared<ParameterBuffer>();
  if (!value || (change == kOSDDataChange &&
                 (!value->GetPtr() || value->GetSize() < sizeof(OsdRegionData))))
    return;

  // An owner released by eviction may re-enter the encoder. Allocate the new
  // node and destroy retired requests outside the critical section.
  decltype(change_list) pending, retired;
  pending.emplace_back(change, std::move(value));
  bool overflow;
  {
    std::lock_guard<std::mutex> guard(change_mtx);
    if (change == kOSDDataChange) {
      auto region = [](const std::shared_ptr<ParameterBuffer> &p) {
        return static_cast<const OsdRegionData *>(p->GetPtr())->region_id;
      };
      const auto id = region(pending.front().second);
      for (auto it = change_list.begin(); it != change_list.end(); ++it) {
        if (it->first == kOSDDataChange && region(it->second) == id) {
          retired.splice(retired.end(), change_list, it);
          break;
        }
      }
    }
    overflow = change_list.size() >= VIDEO_ENC_CHANGE_MAX;
    if (overflow)
      retired.splice(retired.end(), change_list, change_list.begin());
    change_list.splice(change_list.end(), pending);
  }
  if (overflow)
    RKMEDIA_LOGW("Video Encoder: change list reached max cnt:%d. Drop front!\n",
                 VIDEO_ENC_CHANGE_MAX);
}

void VideoEncoder::QueryChange(uint32_t change, void *value, int32_t size) {
  RKMEDIA_LOGW("Video Encoder: %s should be reloaded first!\n", __func__);
  UNUSED(change);
  UNUSED(value);
  UNUSED(size);
}

std::pair<uint32_t, std::shared_ptr<ParameterBuffer>>
VideoEncoder::PeekChange() {
  std::lock_guard<std::mutex> _lg(change_mtx);
  if (change_list.empty())
    return {};
  auto p = std::move(change_list.front());
  change_list.pop_front();
  return p;
}

DEFINE_PART_FINAL_EXPOSE_PRODUCT(VideoEncoder, Encoder)
DEFINE_PART_FINAL_EXPOSE_PRODUCT(AudioEncoder, Encoder)

} // namespace easymedia
