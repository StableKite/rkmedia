// Internal DMA-BUF synchronization. Callers must check both boundaries.
#pragma once

#include "easymedia_export.h"

namespace easymedia {
_LOCAL int SyncDmaBuffer(int fd, bool readonly, bool start);
} // namespace easymedia
