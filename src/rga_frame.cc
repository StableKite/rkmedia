#include "rga_frame.h"

#include <cerrno>

#if defined(RKMEDIA_RKRGA_ENABLED) || defined(RKMEDIA_RGA_EMULATOR)
#include "key_string.h"
#include "rga_filter.h"

#include <climits>
#include <new>
#endif

namespace easymedia {

namespace {
struct FrameRequest {
  const void *input;
  size_t length;
  void *output;
  size_t capacity;
  uint32_t width, height;
  size_t input_stride, output_stride;
  uint32_t direction;
  int64_t pts;

  int Run(bool execute, RgaFrameResult &result) const;
#if defined(RKMEDIA_RKRGA_ENABLED) || defined(RKMEDIA_RGA_EMULATOR)
  int Convert(bool execute, RgaFrameResult &result) const;
#endif
};

#if defined(RKMEDIA_RKRGA_ENABLED) || defined(RKMEDIA_RGA_EMULATOR)
int FrameRequest::Convert(bool execute, RgaFrameResult &result) const {
  if (!input || (!output && capacity) || !width || !height ||
      ((width | height) & 1) || width > INT_MAX || height > INT_MAX ||
      (direction != RGA_NV12_TO_RGBA8888 && direction != RGA_RGBA8888_TO_NV12))
    return -EINVAL;

  const bool to_rgba = direction == RGA_NV12_TO_RGBA8888;
  const size_t y_stride = to_rgba ? input_stride : output_stride;
  const size_t rgba_stride = to_rgba ? output_stride : input_stride;
  if (y_stride < width || y_stride > INT_MAX || rgba_stride % 4 ||
      rgba_stride / 4 < width || rgba_stride / 4 > INT_MAX)
    return -EINVAL;

  const ImageInfo nv12 = {PIX_FMT_NV12, int(width), int(height), int(y_stride),
                          int(height)};
  const ImageInfo rgba = {PIX_FMT_ABGR8888, int(width), int(height),
                          int(rgba_stride / 4), int(height)};
  const auto &src = to_rgba ? nv12 : rgba;
  const auto &dst = to_rgba ? rgba : nv12;
  const int from = CalPixFmtSize(src);
  const int to = CalPixFmtSize(dst);
  if (from <= 0 || to <= 0 || size_t(from) > length)
    return -EINVAL;
  result.required = size_t(to);
  if (capacity < result.required)
    return -ENOSPC;

  // Narrow the non-owning views to the exact raster extents. MediaBuffer
  // predates const input views. RgaFilter only reads the source pixels.
  auto in = std::make_shared<ImageBuffer>(
      MediaBuffer(const_cast<void *>(input), size_t(from)), src);
  auto out = std::make_shared<ImageBuffer>(MediaBuffer(output, size_t(to)), dst);
  in->SetUSTimeStamp(pts);
  const ImageRect rect = {0, 0, int(width), int(height)};
  const std::string param =
      KEY_BUFFER_RECT "=" + TwoImageRectToString({rect, rect});
  RgaFilter filter(param.c_str());
  RgaBackend backend = RgaBackend::Unselected;
  const int status = execute ? filter.ProcessWithBackend(in, out, backend)
                             : filter.Check(in, out, backend);
  result.backend = static_cast<uint32_t>(backend);
  if (!status && execute) {
    result.pts = out->GetUSTimeStamp();
    result.bytes = CalPixFmtSize(dst.pix_fmt, dst.width, dst.height);
  }
  return status;
}
#endif

int FrameRequest::Run(bool execute, RgaFrameResult &result) const {
  result = {};
  result.pts = pts;
#if defined(RKMEDIA_RKRGA_ENABLED) || defined(RKMEDIA_RGA_EMULATOR)
  try {
    result.error = Convert(execute, result);
  } catch (const std::bad_alloc &) {
    result.error = -ENOMEM;
  }
#else
  (void)execute;
  result.error = -ENOSYS;
#endif
  return result.error;
}
} // namespace

int CheckRgaFrame(const void *input, size_t length, void *output,
                  size_t capacity, uint32_t width, uint32_t height,
                  size_t input_stride, size_t output_stride,
                  uint32_t direction, int64_t pts, RgaFrameResult &result) {
  const FrameRequest request = {input, length, output, capacity, width, height,
                                input_stride, output_stride, direction, pts};
  return request.Run(false, result);
}

int ProcessRgaFrame(const void *input, size_t length, void *output,
                    size_t capacity, uint32_t width, uint32_t height,
                    size_t input_stride, size_t output_stride,
                    uint32_t direction, int64_t pts, RgaFrameResult &result) {
  const FrameRequest request = {input, length, output, capacity, width, height,
                                input_stride, output_stride, direction, pts};
  return request.Run(true, result);
}

} // namespace easymedia
