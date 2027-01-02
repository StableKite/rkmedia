// Internal drawing operations shared by RGA filters and camera streams.
#pragma once

#include "buffer.h"
#include <map>

namespace easymedia {

// A missing device can use the emulator. Other errors must propagate.
_LOCAL int RgaDeviceStatus();

#ifdef RKMEDIA_RGA_HAS_IM2D
constexpr int kRga3TileWidth = 80;
_LOCAL int DrawRegion(ImageBuffer *dst, const ImageRect &rect, int color,
                      const OsdInfo *overlay, bool tile_first = false,
                      int overlay_fd = -1);
#endif

int CopyOverlay(const ImageOsd &osd, size_t capacity, OsdInfo &info,
                std::shared_ptr<void> &pixels);
int DrawRegions(const std::shared_ptr<ImageBuffer> &dst,
                const std::vector<ImageBorder> &lines,
                const std::map<int, OsdInfo> &osds, const ImageRect *dst_rect);

} // namespace easymedia
