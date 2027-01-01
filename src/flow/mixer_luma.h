#pragma once

#include "image.h"
#include <mutex>

namespace easymedia {

// Private commands routed to one filter by FilterFlow. Register a request
// before releasing the channel lock so disabling an input cannot miss it.
constexpr unsigned long kMixerReadLuma = 0x564d0001;
constexpr unsigned long kMixerCancelLuma = 0x564d0002;
struct MixerLuma {
  ImageRegionLuma &region;
  std::unique_lock<std::mutex> &channel_lock;
};

} // namespace easymedia
