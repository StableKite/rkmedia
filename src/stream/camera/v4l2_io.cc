// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "v4l2_utils.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#ifdef HAVE_LIBV4L2
#include <libv4l2.h>
#endif

namespace easymedia {

bool SetV4L2IoFunction(v4l2_io *vio, bool use_libv4l2) {
#define SET_WRAPPERS(prefix)                                                   \
  do {                                                                         \
    vio->open_f = prefix##open;                                                \
    vio->close_f = prefix##close;                                              \
    vio->dup_f = prefix##dup;                                                  \
    vio->ioctl_f = prefix##ioctl;                                              \
    vio->read_f = prefix##read;                                                \
    vio->mmap_f = prefix##mmap;                                                \
    vio->munmap_f = prefix##munmap;                                            \
  } while (0)

  if (use_libv4l2) {
#ifdef HAVE_LIBV4L2
    SET_WRAPPERS(v4l2_);
#else
    RKMEDIA_LOGI("libv4l2 is not configured.\n");
    return false;
#endif
  } else {
    SET_WRAPPERS();
  }
  return true;
}

} // namespace easymedia
