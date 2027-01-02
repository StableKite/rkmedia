// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_RGA_H_
#define EASYMEDIA_RGA_H_

#include "buffer.h"
#include "filter.h"
#include "image.h"
#include "media_config.h"

// Public types and the static member declaration need only an incomplete
// type. Keep the vendor header available to existing SDK-based clients.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wgnu-anonymous-struct"
#pragma clang diagnostic ignored "-Wnested-anon-types"
#endif
#if defined(_WIN32) && !defined(RKMEDIA_RKRGA_ENABLED)
class RockchipRga;
#elif defined(__has_include)
#if __has_include(<rga/RockchipRga.h>)
#include <rga/RockchipRga.h>
#elif __has_include(<RockchipRga.h>)
#include <RockchipRga.h>
#else
class RockchipRga;
#endif
#else
#include <rga/RockchipRga.h>
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace easymedia {

class ImageBuffer;

typedef enum { FLIP_NULL, FLIP_H, FLIP_V, FLIP_HV } FlipEnum;

enum class RgaBackend { Unselected = 0, Hardware = 1, Emulator = 2 };

class _API RgaFilter : public Filter {
public:
  RgaFilter(const char *param);
  virtual ~RgaFilter();
  static const char *GetFilterName() { return "rkrga"; }
  virtual int Process(std::shared_ptr<MediaBuffer> input,
                      std::shared_ptr<MediaBuffer> &output) override;

  // Check snapshots the configuration without modifying either buffer or
  // consuming a luma request. ProcessWithBackend checks again and reports
  // the actual selection even when the selected implementation fails.
  int Check(const std::shared_ptr<MediaBuffer> &input,
            const std::shared_ptr<MediaBuffer> &output, RgaBackend &backend);
  int ProcessWithBackend(const std::shared_ptr<MediaBuffer> &input,
                         const std::shared_ptr<MediaBuffer> &output,
                         RgaBackend &backend);

  void SetRects(std::vector<ImageRect> vec_rect);
  static RockchipRga gRkRga;
  virtual int IoCtrl(unsigned long int request _UNUSED, ...) override;

  // Direct controls on this filter. FilterFlow still uses the input index.
  int SetConfig(const RgaConfig &config);
  int GetConfig(RgaConfig &config);
  int SetLine(const ImageBorder &line);
  int GetLine(ImageBorder &line);
  int Show();
  int Hide();
  int GetRegionLuma(ImageRegionLuma &region);
  int StopLuma();

  // SetOsd copies enabled pixels before returning. Disable by id with
  // enable=0. GetOsd uses id and data from osd. Pass null data and zero
  // capacity for metadata only. On -ENOSPC, required is the current byte
  // count and no pixels have been copied. Retry if the overlay changed.
  int SetOsd(const ImageOsd &osd, size_t bytes);
  int GetOsd(ImageOsd &osd, size_t capacity, size_t &required);

private:
  _LOCAL int Run(const std::shared_ptr<MediaBuffer> &input,
                 const std::shared_ptr<MediaBuffer> &output,
                 RgaBackend &backend, bool execute);
  _LOCAL int Control(unsigned long request, void *arg,
                     size_t capacity = SIZE_MAX, size_t *required = nullptr);
  // After initialization, these parameters cannot be changed.
  // Rect must be within the maximum range.
  unsigned int src_max_width;
  unsigned int src_max_height;
  unsigned int dst_max_width;
  unsigned int dst_max_height;
  ConditionLockMutex param_mtx;
  std::vector<ImageRect> vec_rect;
  int rotate;
  FlipEnum flip;
  std::vector<ImageBorder> lines;
  int hide;
  struct Overlay {
    OsdInfo info;
    std::shared_ptr<void> pixels;
  };
  std::map<int, Overlay> osds;
  static_assert(sizeof(osds) == sizeof(std::map<int, OsdInfo>),
                "preserve filter layout");
  std::mutex luma_mutex;
  std::condition_variable luma_cond;
  // Preserve the ABI of the former inline request, including array stride.
  alignas(ImageRegionLuma) std::shared_ptr<ImageRegionLuma> pending_luma;
  bool luma_stopped = false;
  unsigned char abi_reserved[sizeof(ImageRegionLuma) - sizeof(pending_luma) -
                             sizeof(luma_stopped)] _UNUSED;
};

_API int rga_blit(std::shared_ptr<ImageBuffer> src,
                  std::shared_ptr<ImageBuffer> dst,
                  std::vector<ImageBorder> &lines, std::map<int, OsdInfo> osds,
                  ImageRegionLuma *region_luma, ImageRect *src_rect = nullptr,
                  ImageRect *dst_rect = nullptr, int rotate = 0,
                  FlipEnum flip = FLIP_NULL, int hide = 0);

_API int get_rga_format(PixelFormat f);

} // namespace easymedia

#endif // #ifndef EASYMEDIA_RGA_H_
