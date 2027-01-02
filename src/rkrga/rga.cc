// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "rga_filter.h"
#include "regions.h"
#include "dispatch.h"
#include "../dma_sync.h"
#include "../flow/mixer_luma.h"
#include "../parse_number.h"

#include <algorithm>
#include <assert.h>

#include <vector>

#include "buffer.h"
#include "filter.h"
#include "media_config.h"

#ifdef RKMEDIA_RKRGA_ENABLED
#include "rga_c_api.h"
#include <sys/stat.h>
#endif
#ifdef RKMEDIA_RGA_EMULATOR
#include <rga_emulator.h>
#endif

#ifdef RKMEDIA_RGA_HAS_IM2D
#include <im2d.h>
#endif

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_RGA

namespace easymedia {

#ifdef RKMEDIA_RKRGA_ENABLED
RockchipRga RgaFilter::gRkRga;
#endif

namespace {
struct BlitJob {
  const std::shared_ptr<ImageBuffer> &src;
  const std::shared_ptr<ImageBuffer> &dst;
  const std::vector<ImageBorder> &lines;
  const std::map<int, OsdInfo> &osds;
  ImageRegionLuma *region_luma;
  ImageRect *src_rect;
  ImageRect *dst_rect;
  int rotate;
  FlipEnum flip;
  int hide;

  int Run(RgaBackend &backend, bool execute) const;
  int ProbeHardware() const;
  int Hardware() const;
  int Software(bool execute) const;
  bool ConvertsFullFrame() const;
};
} // namespace

static int rga_rect_check(ImageRect *rect, int max_w, int max_h) {
  if (!rect)
    return -1;
  // check x && w
  if ((rect->x < 0) || (rect->w < 0) ||
      ((max_w > 0) && (rect->x > max_w - rect->w)))
    return -1;

  // check y && h
  if ((rect->y < 0) || (rect->h < 0) ||
      ((max_h > 0) && (rect->y > max_h - rect->h)))
    return -1;

  return 0;
}

RgaFilter::RgaFilter(const char *param) : rotate(0), flip(FLIP_NULL), hide(0) {
  std::map<std::string, std::string> params;
  if (!parse_media_param_map(param, params)) {
    SetError(-EINVAL);
    return;
  }
  const std::string &value = params[KEY_BUFFER_RECT];
  auto &&rects = StringToTwoImageRect(value);
  if (rects.size() != 2) {
    RKMEDIA_LOGE("Missing src and dst rects\n");
    SetError(-EINVAL);
    return;
  }
  vec_rect = std::move(rects);

  if (rga_rect_check(&vec_rect[0], 0, 0) ||
      rga_rect_check(&vec_rect[1], 0, 0)) {
    RKMEDIA_LOGE("Invalid src rect:<%d,%d,%d,%d> or dst rect:<%d,%d,%d,%d>\n",
                 vec_rect[0].x, vec_rect[0].y, vec_rect[0].w, vec_rect[0].h,
                 vec_rect[1].x, vec_rect[1].y, vec_rect[1].w, vec_rect[1].h);
    SetError(-EINVAL);
    return;
  }

  // The initialized rectangular frame is the maximum range,
  // and subsequent dynamic modification of the rectangular
  // frame must be within this range.
  for (const auto &rect : vec_rect) {
    if (rect.x > INT_MAX - rect.w || rect.y > INT_MAX - rect.h) {
      SetError(-EINVAL);
      return;
    }
  }
  src_max_width = vec_rect[0].x + vec_rect[0].w;
  src_max_height = vec_rect[0].y + vec_rect[0].h;
  dst_max_width = vec_rect[1].x + vec_rect[1].w;
  dst_max_height = vec_rect[1].y + vec_rect[1].h;

  const std::string &v = params[KEY_BUFFER_ROTATE];
  const std::string &f = params[KEY_BUFFER_FLIP];
  int parsed_flip = FLIP_NULL;
  if ((!v.empty() && !ParseInt(v, rotate)) ||
      (rotate != 0 && rotate != 90 && rotate != 180 && rotate != 270) ||
      (!f.empty() && !ParseInt(f, parsed_flip)) ||
      parsed_flip < FLIP_NULL || parsed_flip > FLIP_HV) {
    SetError(-EINVAL);
    return;
  }
  flip = static_cast<FlipEnum>(parsed_flip);
}

void RgaFilter::SetRects(std::vector<ImageRect> rects) {
  if (rects.size() != 2)
    return;
  AutoLockMutex lock(param_mtx);
  vec_rect = std::move(rects);
}

int RgaFilter::Process(std::shared_ptr<MediaBuffer> input,
                       std::shared_ptr<MediaBuffer> &output) {
  RgaBackend backend;
  return ProcessWithBackend(input, output, backend);
}

int RgaFilter::Check(const std::shared_ptr<MediaBuffer> &input,
                     const std::shared_ptr<MediaBuffer> &output,
                     RgaBackend &backend) {
  return Run(input, output, backend, false);
}

int RgaFilter::ProcessWithBackend(const std::shared_ptr<MediaBuffer> &input,
                                  const std::shared_ptr<MediaBuffer> &output,
                                  RgaBackend &backend) {
  return Run(input, output, backend, true);
}

int RgaFilter::Run(const std::shared_ptr<MediaBuffer> &input,
                   const std::shared_ptr<MediaBuffer> &output,
                   RgaBackend &backend, bool execute) {
  backend = RgaBackend::Unselected;
  if (GetError() < 0 || !input || input->GetType() != Type::Image)
    return -EINVAL;
  if (!output || output->GetType() != Type::Image)
    return -EINVAL;

  auto src = std::static_pointer_cast<easymedia::ImageBuffer>(input);
  auto dst = std::static_pointer_cast<easymedia::ImageBuffer>(output);
  if (!src->IsValid() || !dst->IsValid()) {
    RKMEDIA_LOGE("Src(%zuBytes) or Dst(%zuBytes) Buffer is invalid!\n",
                 src->GetValidSize(), dst->GetValidSize());
    return -EINVAL;
  }

  ImageRect src_rect, dst_rect;
  int cur_rotate, cur_hide;
  FlipEnum cur_flip;
  std::vector<ImageBorder> cur_lines;
  std::map<int, OsdInfo> cur_osds;
  std::vector<std::shared_ptr<void>> owners;
  {
    AutoLockMutex lock(param_mtx);
    if (vec_rect.size() < 2)
      return -EINVAL;
    src_rect = vec_rect[0];
    dst_rect = vec_rect[1];
    cur_rotate = rotate;
    cur_flip = flip;
    cur_hide = hide;
    cur_lines = lines;
    owners.reserve(osds.size());
    for (const auto &entry : osds) {
      owners.push_back(entry.second.pixels);
      cur_osds.emplace(entry.first, entry.second.info);
    }
  }
  std::shared_ptr<ImageRegionLuma> request;
  ImageRegionLuma result;
  {
    std::lock_guard<std::mutex> lock(luma_mutex);
    request = pending_luma;
    if (request)
      result = *request;
  }
  const BlitJob job = {src, dst, cur_lines, cur_osds, request ? &result : nullptr,
                       &src_rect, &dst_rect, cur_rotate, cur_flip, cur_hide};
  const int ret = job.Run(backend, execute);
  if (execute && request) {
    std::lock_guard<std::mutex> lock(luma_mutex);
    // A timed-out request must never complete a subsequent query.
    if (request == pending_luma) {
      if (ret)
        request->region_num = 0;
      else
        *request = result;
      pending_luma.reset();
      luma_cond.notify_all();
    }
  }
  return ret;
}
RgaFilter::~RgaFilter() {}
int get_rga_format(PixelFormat f) {
#ifdef RKMEDIA_RKRGA_ENABLED
  static const std::map<PixelFormat, int> rga_format_map = {
      {PIX_FMT_YUV420P, RK_FORMAT_YCbCr_420_P},
      {PIX_FMT_NV12, RK_FORMAT_YCbCr_420_SP},
      {PIX_FMT_NV21, RK_FORMAT_YCrCb_420_SP},
      {PIX_FMT_YUV422P, RK_FORMAT_YCbCr_422_P},
      {PIX_FMT_NV16, RK_FORMAT_YCbCr_422_SP},
      {PIX_FMT_NV61, RK_FORMAT_YCrCb_422_SP},
      {PIX_FMT_YUYV422, RK_FORMAT_YUYV_422},
      {PIX_FMT_UYVY422, RK_FORMAT_UYVY_422},
      {PIX_FMT_RGB565, RK_FORMAT_RGB_565},
      {PIX_FMT_BGR565, -1},
      {PIX_FMT_RGB888, RK_FORMAT_BGR_888},
      {PIX_FMT_BGR888, RK_FORMAT_RGB_888},
      {PIX_FMT_ARGB8888, RK_FORMAT_BGRA_8888},
      {PIX_FMT_ABGR8888, RK_FORMAT_RGBA_8888}};
  auto it = rga_format_map.find(f);
  if (it != rga_format_map.end())
    return it->second;
#else
  (void)f;
#endif
  return -1;
}

#ifdef RKMEDIA_RGA_HAS_IM2D
static int rga_blit_im2d_once(const std::shared_ptr<ImageBuffer> &src,
                              const std::shared_ptr<ImageBuffer> &dst,
                              ImageRect *src_rect, ImageRect *dst_rect,
                              int rotate, FlipEnum flip, bool use_fd) {
  const int src_format = get_rga_format(src->GetPixelFormat());
  const int dst_format = get_rga_format(dst->GetPixelFormat());
  if (src_format < 0 || dst_format < 0 ||
      src->GetSize() > INT_MAX || dst->GetSize() > INT_MAX)
    return -EINVAL;

  rga_buffer_handle_t src_handle = 0;
  rga_buffer_handle_t dst_handle = 0;
  if (use_fd) {
    if (src->GetFD() < 0 || dst->GetFD() < 0)
      return -EINVAL;
    src_handle = importbuffer_fd(src->GetFD(), static_cast<int>(src->GetSize()));
    dst_handle = importbuffer_fd(dst->GetFD(), static_cast<int>(dst->GetSize()));
  } else {
    if (!src->GetPtr() || !dst->GetPtr())
      return -EINVAL;
    src_handle = importbuffer_virtualaddr(
        src->GetPtr(), static_cast<int>(src->GetSize()));
    dst_handle = importbuffer_virtualaddr(
        dst->GetPtr(), static_cast<int>(dst->GetSize()));
  }

  if (!src_handle || !dst_handle) {
    RKMEDIA_LOGI("IM2D %s import failed: src=%llu dst=%llu\n",
                 use_fd ? "dma-buf" : "virtual",
                 static_cast<unsigned long long>(src_handle),
                 static_cast<unsigned long long>(dst_handle));
    if (src_handle)
      (void)releasebuffer_handle(src_handle);
    if (dst_handle)
      (void)releasebuffer_handle(dst_handle);
    return -EINVAL;
  }

  rga_buffer_t src_buf = wrapbuffer_handle(
      src_handle, src->GetWidth(), src->GetHeight(), src_format,
      src->GetVirWidth(), src->GetVirHeight());
  rga_buffer_t dst_buf = wrapbuffer_handle(
      dst_handle, dst->GetWidth(), dst->GetHeight(), dst_format,
      dst->GetVirWidth(), dst->GetVirHeight());

  im_rect srect = {};
  im_rect drect = {};
  if (src_rect) {
    srect.x = src_rect->x;
    srect.y = src_rect->y;
    srect.width = src_rect->w;
    srect.height = src_rect->h;
  } else {
    srect.width = src->GetWidth();
    srect.height = src->GetHeight();
  }
  if (dst_rect) {
    drect.x = dst_rect->x;
    drect.y = dst_rect->y;
    drect.width = dst_rect->w;
    drect.height = dst_rect->h;
  } else {
    drect.width = dst->GetWidth();
    drect.height = dst->GetHeight();
  }

  int usage = IM_SYNC;
  switch (rotate) {
  case 90:
    usage |= IM_HAL_TRANSFORM_ROT_90;
    break;
  case 180:
    usage |= IM_HAL_TRANSFORM_ROT_180;
    break;
  case 270:
    usage |= IM_HAL_TRANSFORM_ROT_270;
    break;
  default:
    if (flip == FLIP_H)
      usage |= IM_HAL_TRANSFORM_FLIP_H;
    else if (flip == FLIP_V)
      usage |= IM_HAL_TRANSFORM_FLIP_V;
    else if (flip == FLIP_HV)
      usage |= IM_HAL_TRANSFORM_ROT_180;
    break;
  }

  // Validate the user-visible geometry/format before submitting the request.
  // This makes small-image/stride failures actionable instead of collapsing
  // them into the generic RockchipRga EINVAL returned by the kernel path.
  IM_STATUS status = imcheck(src_buf, dst_buf, srect, drect);
  if (status == IM_STATUS_NOERROR) {
    rga_buffer_t pat = {};
    im_rect prect = {};
    status = improcess(src_buf, dst_buf, pat, srect, drect, prect, -1, nullptr,
                       nullptr, usage);
  } else {
    RKMEDIA_LOGI("IM2D %s parameter check failed: status=%d (%s)\n",
                 use_fd ? "dma-buf" : "virtual",
                 static_cast<int>(status), imStrError(status));
  }
  const IM_STATUS dst_release = releasebuffer_handle(dst_handle);
  const IM_STATUS src_release = releasebuffer_handle(src_handle);
  if (status != IM_STATUS_SUCCESS) {
    RKMEDIA_LOGI("IM2D %s path failed: status=%d (%s)\n",
                 use_fd ? "dma-buf" : "virtual",
                 static_cast<int>(status), imStrError(status));
    return -EINVAL;
  }
  if (src_release != IM_STATUS_SUCCESS || dst_release != IM_STATUS_SUCCESS) {
    RKMEDIA_LOGI("IM2D buffer release warning: src=%d dst=%d\n",
                 static_cast<int>(src_release), static_cast<int>(dst_release));
  }
  return 0;
}

static int rga_blit_im2d(const std::shared_ptr<ImageBuffer> &src,
                         const std::shared_ptr<ImageBuffer> &dst,
                         ImageRect *src_rect, ImageRect *dst_rect, int rotate,
                         FlipEnum flip) {
  if (src->GetFD() >= 0 && dst->GetFD() >= 0) {
    const int fd_ret =
        rga_blit_im2d_once(src, dst, src_rect, dst_rect, rotate, flip, true);
    if (fd_ret == 0) {
      RKMEDIA_LOGI("RockchipRga legacy blit rejected request; IM2D dma-buf "
                   "fallback succeeded\n");
      return 0;
    }
  }

  if (src->GetPtr() && dst->GetPtr()) {
    const int va_ret =
        rga_blit_im2d_once(src, dst, src_rect, dst_rect, rotate, flip, false);
    if (va_ret == 0) {
      RKMEDIA_LOGI("RockchipRga legacy blit rejected request; IM2D virtual "
                   "fallback succeeded\n");
      return 0;
    }
  }

  return -EINVAL;
}

static bool PreferPaddedTile(const ImageBuffer &dst, int width) {
  // Narrow DMA fills and blends can fail on RGA3 even with valid rectangles.
  const auto fmt = dst.GetPixelFormat();
  return dst.GetFD() >= 0 && width < kRga3TileWidth &&
         dst.GetWidth() >= kRga3TileWidth &&
         (fmt == PIX_FMT_RGB888 || fmt == PIX_FMT_BGR888);
}

int DrawRegion(ImageBuffer *dst, const ImageRect &rect, int color,
               const OsdInfo *overlay, bool tile_first, int overlay_fd) {
  const int format = get_rga_format(dst->GetPixelFormat());
  if (format < 0 || !dst->GetSize() || dst->GetSize() > INT_MAX)
    return -EINVAL;
  const int size = static_cast<int>(dst->GetSize());
  auto target = dst->GetFD() >= 0 ? importbuffer_fd(dst->GetFD(), size) : 0;
  if (!target && dst->GetPtr())
    target = importbuffer_virtualaddr(dst->GetPtr(), size);
  if (!target)
    return -EIO;
  const auto output = wrapbuffer_handle(target, dst->GetWidth(), dst->GetHeight(),
                                        format, dst->GetVirWidth(), dst->GetVirHeight());
  im_rect area = {rect.x, rect.y, rect.w, rect.h};
  IM_STATUS status = IM_STATUS_FAILED;
  if (!overlay && !tile_first) {
    status = imfill(output, area, color);
  }
  // Some RK3588 DMA buffers are only accessible to RGA3, which rejects
  // narrow inputs. A transparent border lets it blend a wider tile without
  // touching adjacent pixels. Use the original dimensions on other paths.
  if (status != IM_STATUS_SUCCESS) {
    const auto fmt = overlay ? overlay->fmt : PIX_FMT_ARGB8888;
    const bool alpha_output = dst->GetPixelFormat() == PIX_FMT_ARGB8888 ||
                              dst->GetPixelFormat() == PIX_FMT_ABGR8888;
    const bool can_pad = overlay ? fmt == PIX_FMT_ARGB8888 || fmt == PIX_FMT_ABGR8888
                                 : !alpha_output || (uint32_t(color) >> 24) == 255;
    const int width = can_pad && rect.w < kRga3TileWidth &&
                              dst->GetWidth() >= kRga3TileWidth
                          ? kRga3TileWidth : rect.w;
    const bool padded = width != rect.w;
    area.width = width;
    area.x = std::min(rect.x, dst->GetWidth() - width);
    const int bytes = CalPixFmtSize(fmt, width, rect.h);
    const int pixel_format = get_rga_format(fmt);
    std::unique_ptr<void, decltype(&free)> tile(nullptr, free);
    if ((!overlay || padded) && bytes > 0) {
      tile.reset(calloc(1, bytes));
      if (tile) {
        const auto solid = uint32_t(color) | (alpha_output ? 0u : 0xff000000u);
        for (int row = 0; row < rect.h; ++row) {
          auto *line = static_cast<uint32_t *>(tile.get()) +
                       size_t(row) * width + (rect.x - area.x);
          if (overlay) {
            const auto *pixels = static_cast<const uint8_t *>(overlay->data);
            memcpy(line, pixels + size_t(row) * rect.w * 4, size_t(rect.w) * 4);
          } else {
            std::fill_n(line, rect.w, solid);
          }
        }
      }
    }
    void *data = overlay && !padded ? overlay->data : tile.get();
    if (bytes > 0 && pixel_format >= 0 && data) {
      auto source = overlay_fd >= 0 && !padded
                        ? importbuffer_fd(overlay_fd, bytes)
                        : importbuffer_virtualaddr(data, bytes);
      if (source) {
        const auto input = wrapbuffer_handle(source, width, rect.h, pixel_format);
        im_rect src = {0, 0, width, rect.h};
        int mode = IM_SYNC;
        if (overlay || padded)
          mode |= IM_ALPHA_BLEND_SRC_OVER;
        status = improcess(input, output, {}, src, area, {}, -1, nullptr, nullptr, mode);
        releasebuffer_handle(source);
      }
    }
  }
  releasebuffer_handle(target);
  if (status != IM_STATUS_SUCCESS) {
    RKMEDIA_LOGE("IM2D drawing failed: %s\n", imStrError(status));
    return -EIO;
  }
  return 0;
}
#endif

int CopyOverlay(const ImageOsd &osd, size_t capacity, OsdInfo &info,
                std::shared_ptr<void> &pixels) {
  if (!osd.data || osd.x < 0 || osd.y < 0 || osd.w <= 0 || osd.h <= 0 ||
      osd.x > INT_MAX - osd.w || osd.y > INT_MAX - osd.h ||
      get_rga_format(osd.pix_fmt) < 0)
    return -EINVAL;
  const int size = CalPixFmtSize(osd.pix_fmt, osd.w, osd.h);
  if (size <= 0)
    return -EINVAL;
  if (static_cast<size_t>(size) > capacity)
    return -ENOSPC;
  pixels = std::shared_ptr<void>(malloc(size), free);
  if (!pixels)
    return -ENOMEM;
  memcpy(pixels.get(), osd.data, size);
  info = {osd.x, osd.y, osd.w, osd.h, pixels.get(), osd.pix_fmt, osd.enable};
  return 0;
}

int RgaFilter::SetConfig(const RgaConfig &config) {
  auto copy = config;
  return Control(S_RGA_CFG, &copy);
}
int RgaFilter::GetConfig(RgaConfig &config) {
  return Control(G_RGA_CFG, &config);
}
int RgaFilter::SetLine(const ImageBorder &line) {
  auto copy = line;
  return Control(S_RGA_LINE_INFO, &copy);
}
int RgaFilter::GetLine(ImageBorder &line) {
  return Control(G_RGA_LINE_INFO, &line);
}
int RgaFilter::Show() { return Control(S_RGA_SHOW, nullptr); }
int RgaFilter::Hide() { return Control(S_RGA_HIDE, nullptr); }
int RgaFilter::GetRegionLuma(ImageRegionLuma &region) {
  return Control(G_RGA_REGION_LUMA, &region);
}
int RgaFilter::StopLuma() { return Control(S_RGA_STOP_LUMA, nullptr); }
int RgaFilter::SetOsd(const ImageOsd &osd, size_t bytes) {
  auto copy = osd;
  return Control(S_RGA_OSD_INFO, &copy, bytes);
}
int RgaFilter::GetOsd(ImageOsd &osd, size_t capacity, size_t &required) {
  required = 0;
  if (!osd.data && capacity)
    return -EINVAL;
  return Control(G_RGA_OSD_INFO, &osd, capacity, &required);
}

int RgaFilter::IoCtrl(unsigned long int request, ...) {
  switch (request) {
  case S_RGA_SHOW:
  case S_RGA_HIDE:
  case S_RGA_STOP_LUMA:
  case kMixerCancelLuma:
    return Control(request, nullptr);
  case S_RGA_CFG:
  case G_RGA_CFG:
  case S_RGA_LINE_INFO:
  case G_RGA_LINE_INFO:
  case S_RGA_OSD_INFO:
  case G_RGA_OSD_INFO:
  case G_RGA_REGION_LUMA:
  case kMixerReadLuma:
    break;
  default:
    return -1;
  }
  va_list vl;
  va_start(vl, request);
  void *arg = va_arg(vl, void *);
  va_end(vl);
  return arg ? Control(request, arg) : -1;
}

int RgaFilter::Control(unsigned long request, void *arg, size_t capacity,
                       size_t *required) {
  int ret = 0;
  if (GetError() < 0)
    return -1;

  switch (request) {
  case S_RGA_CFG: {
    RgaConfig *new_rga_cfg = (RgaConfig *)arg;
    ImageRect *new_src_rect = &(new_rga_cfg->src_rect);
    ImageRect *new_dst_rect = &(new_rga_cfg->dst_rect);
    int new_rotation = new_rga_cfg->rotation;
    // Both rectangles are expressed in the coordinates of their own buffer.
    if (!new_src_rect->w || !new_src_rect->h || !new_dst_rect->w ||
        !new_dst_rect->h ||
        rga_rect_check(new_src_rect, src_max_width, src_max_height) ||
        rga_rect_check(new_dst_rect, dst_max_width, dst_max_height)) {
      RKMEDIA_LOGE(
          "IoCtrl: Invalid srcRect:<%d,%d,%d,%d> or dstRect:<%d,%d,%d,%d>\n",
          new_src_rect->x, new_src_rect->y, new_src_rect->w, new_src_rect->h,
          new_dst_rect->x, new_dst_rect->y, new_dst_rect->w, new_dst_rect->h);
      ret = -1;
      break;
    }

    if ((new_rotation != 0) && (new_rotation != 90) && (new_rotation != 180) &&
        (new_rotation != 270)) {
      RKMEDIA_LOGE("IoCtrl: Invalid rotation:%d\n", new_rotation);
      ret = -1;
      break;
    }

    param_mtx.lock();
    vec_rect[0].x = new_src_rect->x;
    vec_rect[0].y = new_src_rect->y;
    vec_rect[0].w = new_src_rect->w;
    vec_rect[0].h = new_src_rect->h;
    vec_rect[1].x = new_dst_rect->x;
    vec_rect[1].y = new_dst_rect->y;
    vec_rect[1].w = new_dst_rect->w;
    vec_rect[1].h = new_dst_rect->h;
    rotate = new_rotation;
    param_mtx.unlock();
    break;
  }
  case G_RGA_CFG: {
    RgaConfig *rd_rga_cfg = (RgaConfig *)arg;
    ImageRect *rd_src_rect = &(rd_rga_cfg->src_rect);
    ImageRect *rd_dst_rect = &(rd_rga_cfg->dst_rect);
    int *rd_rotation = &(rd_rga_cfg->rotation);

    param_mtx.lock();
    rd_src_rect->x = vec_rect[0].x;
    rd_src_rect->y = vec_rect[0].y;
    rd_src_rect->w = vec_rect[0].w;
    rd_src_rect->h = vec_rect[0].h;
    rd_dst_rect->x = vec_rect[1].x;
    rd_dst_rect->y = vec_rect[1].y;
    rd_dst_rect->w = vec_rect[1].w;
    rd_dst_rect->h = vec_rect[1].h;
    *rd_rotation = rotate;
    param_mtx.unlock();
    break;
  }
  case S_RGA_LINE_INFO: {
    ImageBorder *line = (ImageBorder *)arg;
    AutoLockMutex lock(param_mtx);
    for (auto &item : lines) {
      if (item.id == line->id) {
        item = *line;
        return 0;
      }
    }
    lines.push_back(*line);
    break;
  }
  case G_RGA_LINE_INFO: {
    auto *line = static_cast<ImageBorder *>(arg);
    AutoLockMutex lock(param_mtx);
    for (const auto &item : lines) {
      if (item.id == line->id) {
        *line = item;
        return 0;
      }
    }
    return -ENOENT;
  }
  case S_RGA_SHOW:
    param_mtx.lock();
    hide = 0;
    param_mtx.unlock();
    break;
  case S_RGA_HIDE:
    param_mtx.lock();
    hide = 1;
    param_mtx.unlock();
    break;
  case S_RGA_OSD_INFO: {
    const auto &osd = *static_cast<const ImageOsd *>(arg);
    if (!osd.enable) {
      AutoLockMutex lock(param_mtx);
      osds.erase(osd.id);
      break;
    }
    OsdInfo info;
    std::shared_ptr<void> pixels;
    int status = CopyOverlay(osd, capacity, info, pixels);
    if (status)
      return status;
    AutoLockMutex lock(param_mtx);
    osds[osd.id] = {info, std::move(pixels)};
    break;
  }
  case G_RGA_OSD_INFO: {
    auto &osd = *static_cast<ImageOsd *>(arg);
    AutoLockMutex lock(param_mtx);
    auto it = osds.find(osd.id);
    if (it == osds.end())
      return -ENOENT;
    const auto &info = it->second.info;
    const int size = CalPixFmtSize(info.fmt, info.w, info.h);
    if (size <= 0)
      return -EINVAL;
    if (required)
      *required = static_cast<size_t>(size);
    if (osd.data) {
      if (!required && (osd.w != info.w || osd.h != info.h ||
                        osd.pix_fmt != info.fmt))
        return -EINVAL;
      if (static_cast<size_t>(size) > capacity)
        return -ENOSPC;
      memcpy(osd.data, info.data, size);
    }
    osd.x = info.x;
    osd.y = info.y;
    osd.w = info.w;
    osd.h = info.h;
    osd.pix_fmt = info.fmt;
    osd.enable = info.enable;
    break;
  }
  case S_RGA_STOP_LUMA: {
    std::lock_guard<std::mutex> lock(luma_mutex);
    luma_stopped = true;
    pending_luma.reset();
    luma_cond.notify_all();
    break;
  }
  case kMixerCancelLuma: {
    std::lock_guard<std::mutex> lock(luma_mutex);
    if (pending_luma) {
      pending_luma->region_num = 0;
      pending_luma.reset();
      luma_cond.notify_all();
    }
    return 0;
  }
  case kMixerReadLuma:
  case G_RGA_REGION_LUMA: {
    auto *mixer = request == kMixerReadLuma ? static_cast<MixerLuma *>(arg) : nullptr;
    auto *rl = mixer ? &mixer->region : static_cast<ImageRegionLuma *>(arg);
    if (!rl || !rl->region_num || rl->region_num > REGION_LUMA_MAX)
      return -EINVAL;
    std::unique_lock<std::mutex> lock(luma_mutex);
    if (luma_stopped)
      return -ECANCELED;
    if (pending_luma)
      return -EBUSY;
    auto query = std::make_shared<ImageRegionLuma>(*rl);
    pending_luma = query;
    if (mixer)
      mixer->channel_lock.unlock();
    auto done = [&] { return pending_luma != query; };
    if (rl->ms <= 0) {
      luma_cond.wait(lock, done);
    } else if (!luma_cond.wait_for(lock, std::chrono::milliseconds(rl->ms), done)) {
      pending_luma.reset();
      memset(rl->luma_data, 0, sizeof(rl->luma_data));
      return -ETIMEDOUT;
    }
    if (luma_stopped)
      return -ECANCELED;
    if (!query->region_num)
      return -EIO;
    *rl = *query;
    break;
  }
  default:
    ret = -1;
    RKMEDIA_LOGE("Not support IoCtrl cmd(%ld)\n", request);
    break;
  }

  return ret;
}

#if defined(RKMEDIA_RKRGA_ENABLED) && !defined(NDEBUG)
static void dummp_rga_info(rga_info_t info, std::string name) {
  RKMEDIA_LOGD("### %s dummp info:\n", name.c_str());
  RKMEDIA_LOGD("\t info.fd = %d\n", info.fd);
  RKMEDIA_LOGD("\t info.mmuFlag = %d\n", info.mmuFlag);
  RKMEDIA_LOGD("\t info.rotation = %d\n", info.rotation);
  RKMEDIA_LOGD("\t info.blend = %d\n", info.blend);
  RKMEDIA_LOGD("\t info.virAddr = %p\n", info.virAddr);
  RKMEDIA_LOGD("\t info.phyAddr = %p\n", info.phyAddr);
  RKMEDIA_LOGD("\t info.rect.xoffset = %d\n", info.rect.xoffset);
  RKMEDIA_LOGD("\t info.rect.yoffset = %d\n", info.rect.yoffset);
  RKMEDIA_LOGD("\t info.rect.width = %d\n", info.rect.width);
  RKMEDIA_LOGD("\t info.rect.height = %d\n", info.rect.height);
  RKMEDIA_LOGD("\t info.rect.wstride = %d\n", info.rect.wstride);
  RKMEDIA_LOGD("\t info.rect.hstride = %d\n", info.rect.hstride);
  RKMEDIA_LOGD("\t info.rect.format = %d\n", info.rect.format);
  RKMEDIA_LOGD("\t info.rect.size = %d\n", info.rect.size);
}
#endif

static bool ValidImage(const std::shared_ptr<ImageBuffer> &buffer,
                       bool reading = false) {
  if (!buffer || !buffer->IsValid() || buffer->GetWidth() <= 0 ||
      buffer->GetHeight() <= 0 || buffer->GetWidth() > buffer->GetVirWidth() ||
      buffer->GetHeight() > buffer->GetVirHeight() ||
      (buffer->GetFD() < 0 && !buffer->GetPtr()))
    return false;
  const int bytes = CalPixFmtSize(buffer->GetImageInfo());
  return bytes > 0 && size_t(bytes) <= buffer->GetSize() &&
         buffer->GetValidSize() <= buffer->GetSize() &&
         (!reading || size_t(bytes) <= buffer->GetValidSize());
}

#ifdef RKMEDIA_RKRGA_ENABLED
int DrawRegions(const std::shared_ptr<ImageBuffer> &dst,
                const std::vector<ImageBorder> &lines,
                const std::map<int, OsdInfo> &osds, const ImageRect *dst_rect) {
  if (lines.empty() && osds.empty())
    return 0;
  if (!ValidImage(dst) || get_rga_format(dst->GetPixelFormat()) < 0)
    return -EINVAL;
  rga_info_t src_info, dst_info = {}, pat_info;
  dst_info.fd = dst->GetFD();
  if (dst_info.fd < 0)
    dst_info.virAddr = dst->GetPtr();
  dst_info.mmuFlag = 1;
  for (auto &line : lines) {
    if (!line.enable)
      continue;
    const int dx = dst_rect && line.offset ? dst_rect->x : 0;
    const int dy = dst_rect && line.offset ? dst_rect->y : 0;
    if (line.x < 0 || line.y < 0 || line.w <= 0 || line.h <= 0 ||
        int64_t(dx) + line.x + line.w > dst->GetWidth() ||
        int64_t(dy) + line.y + line.h > dst->GetHeight())
      return -EINVAL;
    int x = dx + line.x, y = dy + line.y, w = line.w, h = line.h;
#ifdef RKMEDIA_RGA_HAS_IM2D
    if (PreferPaddedTile(*dst, w) &&
        !DrawRegion(dst.get(), {x, y, w, h}, line.color, nullptr, true))
      continue;
#endif
    dst_info.color = line.color;
    rga_set_rect(&dst_info.rect, x, y, w, h, dst->GetVirWidth(),
                 dst->GetVirHeight(), get_rga_format(dst->GetPixelFormat()));
    if (RgaFilter::gRkRga.RkRgaCollorFill(&dst_info)) {
#ifdef RKMEDIA_RGA_HAS_IM2D
      if (!DrawRegion(dst.get(), {x,y,w,h}, line.color, nullptr))
        continue;
#endif
      RKMEDIA_LOGE("RGA failed to fill region %d\n", line.id);
      return -EIO;
    }
  }

  for (auto &osd : osds) {
    if (!osd.second.enable)
      continue;
    const auto &info = osd.second;
    ImageRect area = {info.x, info.y, info.w, info.h};
    if (!info.data || !area.w || !area.h || get_rga_format(info.fmt) < 0 ||
        rga_rect_check(&area, dst->GetWidth(), dst->GetHeight()))
      return -EINVAL;

#ifdef RKMEDIA_RGA_HAS_IM2D
    const bool tried_tile = PreferPaddedTile(*dst, area.w) &&
                            (info.fmt == PIX_FMT_ARGB8888 ||
                             info.fmt == PIX_FMT_ABGR8888);
    if (tried_tile && !DrawRegion(dst.get(), area, 0, &info))
      continue;
#endif
    memcpy(&src_info, &dst_info, sizeof(rga_info_t));
    src_info.blend = 0xff0501;
    rga_set_rect(&src_info.rect, osd.second.x, osd.second.y, osd.second.w,
                 osd.second.h, dst->GetVirWidth(), dst->GetVirHeight(),
                 get_rga_format(dst->GetPixelFormat()));
    memset(&pat_info, 0, sizeof(rga_info_t));
    pat_info.virAddr = osd.second.data;
    pat_info.mmuFlag = 1;
    rga_set_rect(&pat_info.rect, 0, 0, osd.second.w, osd.second.h, osd.second.w,
                 osd.second.h, get_rga_format(osd.second.fmt));
    if (RgaFilter::gRkRga.RkRgaBlit(&src_info, &src_info, &pat_info)) {
#ifdef RKMEDIA_RGA_HAS_IM2D
      if (!tried_tile && !DrawRegion(dst.get(), area, 0, &info))
        continue;
#endif
      RKMEDIA_LOGE("RGA failed to blend region %d\n", osd.first);
      return -EIO;
    }
  }

  return 0;
}

#endif

int rga_blit(std::shared_ptr<ImageBuffer> src, std::shared_ptr<ImageBuffer> dst,
             std::vector<ImageBorder> &lines, std::map<int, OsdInfo> osds,
             ImageRegionLuma *region_luma, ImageRect *src_rect,
             ImageRect *dst_rect, int rotate, FlipEnum flip, int hide) {
  const BlitJob job = {src, dst, lines, osds, region_luma, src_rect,
                       dst_rect, rotate, flip, hide};
  RgaBackend backend;
  return job.Run(backend, true);
}

static bool FullRect(const ImageRect *rect, const ImageBuffer &image) {
  return !rect || (!rect->x && !rect->y && rect->w == image.GetWidth() &&
                   rect->h == image.GetHeight());
}

bool BlitJob::ConvertsFullFrame() const {
  if (rotate || flip != FLIP_NULL || hide || region_luma || !osds.empty() ||
      std::any_of(lines.begin(), lines.end(),
                  [](const ImageBorder &line) { return line.enable != 0; }) ||
      !FullRect(src_rect, *src) || !FullRect(dst_rect, *dst) ||
      src->GetWidth() != dst->GetWidth() || src->GetHeight() != dst->GetHeight())
    return false;
  const auto in = src->GetPixelFormat(), out = dst->GetPixelFormat();
  return (in == PIX_FMT_NV12 && out == PIX_FMT_ABGR8888) ||
         (in == PIX_FMT_ABGR8888 && out == PIX_FMT_NV12);
}

int RgaDeviceStatus() {
#ifndef RKMEDIA_RKRGA_ENABLED
  return -ENODEV;
#else
  struct stat device;
  if (stat("/dev/rga", &device))
    return errno == ENOENT || errno == ENOTDIR ? -ENODEV : -EIO;
  return S_ISCHR(device.st_mode) ? 0 : -EIO;
#endif
}

int BlitJob::ProbeHardware() const {
#ifndef RKMEDIA_RKRGA_ENABLED
  return -ENODEV;
#else
  if (get_rga_format(src->GetPixelFormat()) < 0 ||
      get_rga_format(dst->GetPixelFormat()) < 0)
    return -ENOTSUP;
#ifdef RKMEDIA_RGA_EMULATOR
  const int device = RgaDeviceStatus();
  if (device)
    return device;
#ifdef RKMEDIA_RGA_HAS_IM2D
  if (ConvertsFullFrame()) {
    auto wrap = [](const std::shared_ptr<ImageBuffer> &buffer) {
      const auto &i = buffer->GetImageInfo();
      const int fmt = get_rga_format(i.pix_fmt);
      return buffer->GetFD() >= 0
                 ? wrapbuffer_fd_t(buffer->GetFD(), i.width, i.height,
                                   i.vir_width, i.vir_height, fmt)
                 : wrapbuffer_virtualaddr_t(buffer->GetPtr(), i.width, i.height,
                                            i.vir_width, i.vir_height, fmt);
    };
    const IM_STATUS status = imcheck_t(wrap(src), wrap(dst), {}, {}, {}, {}, 0);
    if (status == IM_STATUS_NOT_SUPPORTED)
      return -ENOTSUP;
    if (status == IM_STATUS_INVALID_PARAM || status == IM_STATUS_ILLEGAL_PARAM)
      return -EINVAL;
    if (status != IM_STATUS_NOERROR && status != IM_STATUS_SUCCESS)
      return -EIO;
  }
#endif
#endif
  return 0;
#endif
}

int BlitJob::Software(bool execute) const {
#ifndef RKMEDIA_RGA_EMULATOR
  (void)execute;
  return -ENOTSUP;
#else
  if (!ConvertsFullFrame() || !src->GetPtr() || !dst->GetPtr())
    return -ENOTSUP;
  const bool to_rgba = src->GetPixelFormat() == PIX_FMT_NV12;
  const auto &nv12 = to_rgba ? src : dst;
  // The provider places chroma immediately after the visible luma rows.
  if (nv12->GetVirHeight() != nv12->GetHeight())
    return -ENOTSUP;
  auto convert = execute ? rga_emulator_convert_nv12_rgba8888
                         : rga_emulator_check_nv12_rgba8888;
  if (execute) {
    if (SyncDmaBuffer(src->GetFD(), true, true))
      return -EIO;
    if (SyncDmaBuffer(dst->GetFD(), false, true)) {
      SyncDmaBuffer(src->GetFD(), true, false);
      return -EIO;
    }
  }
  const int status = convert(
      src->GetPtr(), src->GetValidSize(), dst->GetPtr(), dst->GetSize(),
      src->GetWidth(), src->GetHeight(),
      size_t(src->GetVirWidth()) * (to_rgba ? 1 : 4),
      size_t(dst->GetVirWidth()) * (to_rgba ? 4 : 1),
      to_rgba ? RGA_EMULATOR_NV12_TO_RGBA8888 : RGA_EMULATOR_RGBA8888_TO_NV12,
      RGA_EMULATOR_BT601_LIMITED, RGA_EMULATOR_RGA3_0);
  if (execute) {
    const int written = SyncDmaBuffer(dst->GetFD(), false, false);
    if (SyncDmaBuffer(src->GetFD(), true, false) || written) {
      dst->SetValidSize(0);
      return -EIO;
    }
  }
  if (status == RGA_EMULATOR_UNSUPPORTED)
    return -ENOTSUP;
  if (status == RGA_EMULATOR_INVALID_GEOMETRY ||
      status == RGA_EMULATOR_OVERLAPPING_STORAGE)
    return -EINVAL;
  if (status != RGA_EMULATOR_OK)
    return -EIO;
  if (execute) {
    dst->SetValidSize(CalPixFmtSize(dst->GetImageInfo()));
    dst->SetUSTimeStamp(src->GetUSTimeStamp());
    dst->SetAtomicClock(src->GetAtomicClock());
  }
  return 0;
#endif
}

int BlitJob::Run(RgaBackend &backend, bool execute) const {
  backend = RgaBackend::Unselected;
  if (!ValidImage(src, true) || !ValidImage(dst))
    return -EINVAL;
  if ((src_rect && rga_rect_check(src_rect, src->GetVirWidth(),
                                  src->GetVirHeight())) ||
      (dst_rect && rga_rect_check(dst_rect, dst->GetVirWidth(),
                                  dst->GetVirHeight())) ||
      (region_luma && region_luma->region_num > REGION_LUMA_MAX))
    return -EINVAL;
  if (ConvertsFullFrame()) {
    if ((src->GetWidth() | src->GetHeight()) & 1)
      return -EINVAL;
    if (src->GetFD() >= 0 && src->GetFD() == dst->GetFD())
      return -EINVAL;
    if (src->GetPtr() && dst->GetPtr()) {
      const auto a = reinterpret_cast<uintptr_t>(src->GetPtr());
      const auto b = reinterpret_cast<uintptr_t>(dst->GetPtr());
      if (a <= b ? b - a < src->GetValidSize() : a - b < dst->GetSize())
        return -EINVAL;
    }
  }
#ifndef RKMEDIA_RGA_EMULATOR
  // Legacy hardware-only processing does not need a per-frame device lookup.
  if (!execute) {
    const int device = RgaDeviceStatus();
    if (device)
      return device;
  }
#endif
  return rga::Dispatch(ProbeHardware(), execute, backend,
                       [this] { return Hardware(); },
                       [this](bool run) { return Software(run); });
}

int BlitJob::Hardware() const {
#ifndef RKMEDIA_RKRGA_ENABLED
  return -ENODEV;
#else
  rga_info_t src_info, dst_info;
  memset(&src_info, 0, sizeof(src_info));
  src_info.fd = src->GetFD();
  if (src_info.fd < 0)
    src_info.virAddr = src->GetPtr();
  src_info.mmuFlag = 1;
  switch (rotate) {
  case 0:
    src_info.rotation = 0;
    break;
  case 90:
    src_info.rotation = HAL_TRANSFORM_ROT_90;
    break;
  case 180:
    src_info.rotation = HAL_TRANSFORM_ROT_180;
    break;
  case 270:
    src_info.rotation = HAL_TRANSFORM_ROT_270;
    break;
  default:
    RKMEDIA_LOGW("rotate is not valid! use default:0");
    src_info.rotation = 0;
    break;
  }
  if (!src_info.rotation) {
    switch (flip) {
    case FLIP_H:
      src_info.rotation = HAL_TRANSFORM_FLIP_H;
      break;
    case FLIP_V:
      src_info.rotation = HAL_TRANSFORM_FLIP_V;
      break;
    case FLIP_HV:
      src_info.rotation = HAL_TRANSFORM_ROT_180;
      break;
    default:
      break;
    }
  }
  if (src_rect)
    rga_set_rect(&src_info.rect, src_rect->x, src_rect->y, src_rect->w,
                 src_rect->h, src->GetVirWidth(), src->GetVirHeight(),
                 get_rga_format(src->GetPixelFormat()));
  else
    rga_set_rect(&src_info.rect, 0, 0, src->GetWidth(), src->GetHeight(),
                 src->GetVirWidth(), src->GetVirHeight(),
                 get_rga_format(src->GetPixelFormat()));

  memset(&dst_info, 0, sizeof(dst_info));
  dst_info.fd = dst->GetFD();
  if (dst_info.fd < 0)
    dst_info.virAddr = dst->GetPtr();
  dst_info.mmuFlag = 1;
  if (dst_rect)
    rga_set_rect(&dst_info.rect, dst_rect->x, dst_rect->y, dst_rect->w,
                 dst_rect->h, dst->GetVirWidth(), dst->GetVirHeight(),
                 get_rga_format(dst->GetPixelFormat()));
  else
    rga_set_rect(&dst_info.rect, 0, 0, dst->GetWidth(), dst->GetHeight(),
                 dst->GetVirWidth(), dst->GetVirHeight(),
                 get_rga_format(dst->GetPixelFormat()));

#ifndef NDEBUG
  dummp_rga_info(src_info, "SrcInfo");
  dummp_rga_info(dst_info, "DstInfo");
#endif

  int ret;
  if (hide)
    ret = RgaFilter::gRkRga.RkRgaCollorFill(&dst_info);
  else
    ret = RgaFilter::gRkRga.RkRgaBlit(&src_info, &dst_info, NULL);
#ifdef RKMEDIA_RGA_HAS_IM2D
  // Keep the alternate hardware import path for legacy operations. Once
  // a full-frame conversion has been submitted, preserve its driver error.
#ifdef RKMEDIA_RGA_EMULATOR
  const bool retry_import = !ConvertsFullFrame();
#else
  const bool retry_import = true;
#endif
  if (ret && retry_import) {
    ImageRect area = {0, 0, dst->GetWidth(), dst->GetHeight()};
    ret = hide ? DrawRegion(dst.get(), dst_rect ? *dst_rect : area, 0, nullptr)
               : rga_blit_im2d(src, dst, src_rect, dst_rect, rotate, flip);
  }
#endif
  if (ret) {
    dst->SetValidSize(0);
    RKMEDIA_LOGI("Fail to RkRgaBlit, ret=%d\n", ret);
    return ret;
  } else {
    size_t valid_size = CalPixFmtSize(dst->GetPixelFormat(), dst->GetVirWidth(),
                                      dst->GetVirHeight(), 0);
    dst->SetValidSize(valid_size);
    // A standalone conversion can reuse an older output buffer. A mixer
    // instead needs the maximum timestamp of all contributing inputs.
    if (ConvertsFullFrame() || src->GetUSTimeStamp() > dst->GetUSTimeStamp())
      dst->SetUSTimeStamp(src->GetUSTimeStamp());
    dst->SetAtomicClock(src->GetAtomicClock());
  }

  ret = DrawRegions(dst, lines, osds, dst_rect);
  if (ret)
    return ret;

  if (region_luma && region_luma->region_num > 0) {
    int x, y, w, h;
    if (dst_rect && region_luma->offset) {
      x = dst_rect->x;
      y = dst_rect->y;
      w = dst_rect->w;
      h = dst_rect->h;
    } else {
      x = 0;
      y = 0;
      w = dst->GetWidth();
      h = dst->GetHeight();
    }
    if (!dst->GetPtr() || dst->GetVirWidth() <= 0 || dst->GetVirHeight() <= 0 ||
        static_cast<size_t>(dst->GetVirWidth()) > dst->GetSize() / dst->GetVirHeight())
      return -EINVAL;
    int step = 1, start = 0;
    switch (dst->GetPixelFormat()) {
    case PIX_FMT_YUV420P:
    case PIX_FMT_NV12:
    case PIX_FMT_NV21:
    case PIX_FMT_YUV422P:
    case PIX_FMT_NV16:
    case PIX_FMT_NV61:
      break;
    case PIX_FMT_YUYV422:
    case PIX_FMT_UYVY422:
      step = 2;
      start = dst->GetPixelFormat() == PIX_FMT_UYVY422 ? 1 : 0;
      break;
    default:
      return -EINVAL;
    }
    dst->BeginCPUAccess(true);
    memset(region_luma->luma_data, 0, sizeof(region_luma->luma_data));
    for (unsigned int i = 0; i < region_luma->region_num; i++) {
      auto &region = region_luma->region[i];
      if (!region.w || !region.h || w <= 0 || h <= 0 ||
          rga_rect_check(&region, w, h))
        continue;
      const size_t stride = size_t(dst->GetVirWidth()) * step;
      const auto *pixels = static_cast<const uint8_t *>(dst->GetPtr()) +
                           (y + region.y) * stride + (x + region.x) * step + start;
      uint64_t sum = 0;
      for (int row = 0; row < region.h; ++row) {
        const auto *line = pixels + row * stride;
        for (int col = 0; col < region.w; ++col)
          sum += line[col * step];
      }
      region_luma->luma_data[i] = sum;
    }
    dst->EndCPUAccess(true);
  }

  return ret;
#endif
}

class _PRIVATE_SUPPORT_FMTS : public SupportMediaTypes {
public:
  _PRIVATE_SUPPORT_FMTS() {
    types.append(TYPENEAR(IMAGE_YUV420P));
    types.append(TYPENEAR(IMAGE_NV12));
    types.append(TYPENEAR(IMAGE_NV21));
    types.append(TYPENEAR(IMAGE_YUV422P));
    types.append(TYPENEAR(IMAGE_NV16));
    types.append(TYPENEAR(IMAGE_NV61));
    types.append(TYPENEAR(IMAGE_YUYV422));
    types.append(TYPENEAR(IMAGE_UYVY422));
    types.append(TYPENEAR(IMAGE_RGB565));
    types.append(TYPENEAR(IMAGE_BGR565));
    types.append(TYPENEAR(IMAGE_RGB888));
    types.append(TYPENEAR(IMAGE_BGR888));
    types.append(TYPENEAR(IMAGE_ARGB8888));
    types.append(TYPENEAR(IMAGE_ABGR8888));
  }
};
static _PRIVATE_SUPPORT_FMTS priv_fmts;

DEFINE_COMMON_FILTER_FACTORY(RgaFilter)
const char *FACTORY(RgaFilter)::ExpectedInputDataType() {
  return priv_fmts.types.c_str();
}
const char *FACTORY(RgaFilter)::OutPutDataType() {
  return priv_fmts.types.c_str();
}

} // namespace easymedia
