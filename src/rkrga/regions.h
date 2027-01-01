// Internal drawing operations shared by RGA filters and camera streams.
#pragma once

#include "buffer.h"
#include <map>

namespace easymedia {

int CopyOverlay(const ImageOsd &osd, size_t capacity, OsdInfo &info,
                std::shared_ptr<void> &pixels);
int DrawRegions(const std::shared_ptr<ImageBuffer> &dst,
                const std::vector<ImageBorder> &lines,
                const std::map<int, OsdInfo> &osds, const ImageRect *dst_rect);

} // namespace easymedia
