// Private metadata shared by the motion flow and the MPP adapter.
#ifndef EASYMEDIA_MOTION_METADATA_H_
#define EASYMEDIA_MOTION_METADATA_H_

#include "buffer.h"

namespace easymedia {

// Related pointers are untyped. In particular slot zero can hold an upstream
// image or a pool lease. Tag our result without changing MediaBuffer's ABI.
inline void *MotionResultTag() {
  static char tag;
  return &tag;
}

inline std::shared_ptr<ImageBuffer>
WithMotionResult(const std::shared_ptr<ImageBuffer> &image,
                 const std::shared_ptr<MediaBuffer> &result) {
  auto frame = std::make_shared<ImageBuffer>(*image);
  auto &refs = frame->GetRelatedSPtrs();
  // The original image owns all prior references, including any pool lease.
  refs.clear();
  refs.reserve(3);
  refs.emplace_back(result);
  refs.emplace_back(result, MotionResultTag());
  refs.emplace_back(image);
  return frame;
}

inline std::shared_ptr<MediaBuffer> GetMotionResult(MediaBuffer &frame) {
  const auto &refs = frame.GetRelatedSPtrs();
  if (refs.size() < 2 || !refs[0] || refs[1].get() != MotionResultTag() ||
      refs[0].owner_before(refs[1]) || refs[1].owner_before(refs[0]))
    return nullptr;
  return std::static_pointer_cast<MediaBuffer>(refs[0]);
}

} // namespace easymedia
#endif
