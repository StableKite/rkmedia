// Shared validation and luma access for Rockchip detection flows.
#ifndef EASYMEDIA_DETECTION_H_
#define EASYMEDIA_DETECTION_H_

#include "../parse_number.h"
#include "buffer.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace easymedia {
namespace detection {

inline bool ValidSize(int width, int height) {
  return width > 0 && height > 0 && width <= UINT16_MAX &&
         height <= UINT16_MAX && width <= INT_MAX / height;
}

template <class Region>
std::unique_ptr<Region[]> Regions(const ImageRect *rects, int count,
                                  int capacity, int width, int height) {
  if (count < 0 || count > capacity || (count && !rects))
    return nullptr;
  // Motion detection reads up to a zero flag. Keep the sentinel also for
  // a disabled or empty ROI list.
  std::unique_ptr<Region[]> regions(new (std::nothrow) Region[count + 1]());
  if (!regions)
    return nullptr;
  for (int i = 0; i < count; ++i) {
    auto &r = rects[i];
    if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || r.w > width - r.x ||
        r.h > height - r.y)
      return nullptr;
    auto &dst = regions[i];
    dst.flag = 1;
    dst.up_left[0] = r.y;
    dst.up_left[1] = r.x;
    dst.down_right[0] = r.y + r.h;
    dst.down_right[1] = r.x + r.w;
  }
  return regions;
}

template <class Rect, class Region>
void CopyRect(Rect &dst, const Region &src) {
  dst.x = src.up_left[1];
  dst.y = src.up_left[0];
  dst.w = src.down_right[1] - dst.x;
  dst.h = src.down_right[0] - dst.y;
}

// Both vendor interfaces take a tightly packed Y plane with no stride.
// Use the original mapping for planar input when possible. Keep scratch
// storage on the processing thread's flow for padded or packed input.
class Luma {
public:
  Luma(MediaBuffer *src, int width, int height, std::vector<uint8_t> &scratch) {
    if (!src || src->GetType() != Type::Image || !src->GetPtr())
      return;
    auto fmt = src->GetPixelFormat();
    const bool packed = fmt == PIX_FMT_YUYV422 || fmt == PIX_FMT_UYVY422;
    if (!packed && fmt != PIX_FMT_NV12 && fmt != PIX_FMT_NV21 &&
        fmt != PIX_FMT_NV16 && fmt != PIX_FMT_NV61 && fmt != PIX_FMT_YUV420P &&
        fmt != PIX_FMT_YUV422P)
      return;
    const auto &info = static_cast<ImageBuffer *>(src)->GetImageInfo();
    if (info.width != width || info.height != height ||
        info.vir_width < width || info.vir_height < height)
      return;
    const uint64_t stride = uint64_t(info.vir_width) * (packed ? 2 : 1);
    const uint64_t size = stride * (height - 1) + width * (packed ? 2 : 1);
    if (size > src->GetSize() || size > src->GetValidSize())
      return;
    const bool direct = !packed && info.vir_width == width;
    if (!direct)
      scratch.resize(size_t(width) * height);
    if (src->IsHwBuffer()) {
      mapped = src;
      mapped->BeginCPUAccess(true);
    }
    auto base = static_cast<uint8_t *>(src->GetPtr());
    if (direct) {
      data = base;
      return;
    }
    for (int y = 0; y < height; ++y) {
      auto row = base + y * stride;
      auto dst = scratch.data() + size_t(y) * width;
      if (packed) {
        const int offset = fmt == PIX_FMT_UYVY422 ? 1 : 0;
        for (int x = 0; x < width; ++x)
          dst[x] = row[2 * x + offset];
      } else {
        memcpy(dst, row, width);
      }
    }
    data = scratch.data();
    Release();
  }
  Luma(const Luma &) = delete;
  Luma &operator=(const Luma &) = delete;
  ~Luma() { Release(); }
  void *Get() const { return data; }

private:
  void Release() {
    if (mapped)
      mapped->EndCPUAccess(true);
    mapped = nullptr;
  }
  MediaBuffer *mapped = nullptr;
  void *data = nullptr;
};

} // namespace detection
} // namespace easymedia
#endif
