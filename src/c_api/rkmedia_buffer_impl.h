// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef __RK_BUFFER_IMPL_
#define __RK_BUFFER_IMPL_

#include <atomic>

#include "buffer.h"
#include "flow.h"

#include "rkmedia_buffer.h"

namespace easymedia {
_LOCAL int SyncDmaBuffer(int fd, bool readonly, bool start);
}

typedef struct _rkMEDIA_BUFFER_S {
  // Only original callback handles count against the channel depth.
  std::atomic<RK_U32> *outstanding = nullptr;
  MB_TYPE_E type = MB_TYPE_COMMON;
  bool is_view = false;
  void *ptr = nullptr;
  int fd = -1;
  size_t size = 0;
  MOD_ID_E mode_id = RK_ID_UNKNOW;
  RK_U16 chn_id = 0;
  RK_U64 timestamp = 0;
  RK_U32 flag = 0;
  RK_U32 tsvc_level = 0;
  std::shared_ptr<easymedia::MediaBuffer> rkmedia_mb;
  MB_IMAGE_INFO_S stImageInfo = {};
} MEDIA_BUFFER_IMPLE;

#endif // __RK_BUFFER_IMPL_
