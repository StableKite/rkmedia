// Standalone client. Only uses public RKMedia headers and the standard library.
#include "check.h"
#include "decoder.h"
#include "rga_frame.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

using namespace easymedia;
namespace {
using Bytes = std::vector<unsigned char>;
constexpr int64_t pts = (1LL << 42) + 71;
constexpr unsigned w = 128, h = 64;
constexpr size_t n = w * h;

void RoundTrip(uint32_t backend, size_t y_stride, size_t rgba_stride) {
  Bytes yuv(y_stride * h * 3 / 2, 0x5a);
  for (size_t y = 0; y < h; ++y)
    memset(yuv.data() + y * y_stride, 81, w);
  for (size_t y = h; y < h * 3 / 2; ++y) {
    for (size_t x = 0; x < w; x += 2) {
      yuv[y * y_stride + x] = 90;
      yuv[y * y_stride + x + 1] = 240;
    }
  }
  const auto original = yuv;
  const size_t size = rgba_stride * h;
  Bytes rgba(size + 16, 0x5a);
  RgaFrameResult result = {};
  for (auto call : {CheckRgaFrame, ProcessRgaFrame}) {
    auto reject = [&](size_t length, size_t capacity, uint32_t width,
                      uint32_t height, size_t from, size_t to,
                      uint32_t direction, int expected) {
      result.backend = 42;
      result.bytes = 19;
      CHECK(call(yuv.data(), length, rgba.data(), capacity, width, height,
                 from, to, direction, pts, result) == expected);
      CHECK(result.error == expected && !result.backend && !result.bytes);
      CHECK(result.pts == pts && yuv == original);
      CHECK(rgba == Bytes(size + 16, 0x5a));
    };
    reject(yuv.size(), size, w, h, 127, rgba_stride, 0, -EINVAL);
    reject(yuv.size(), size, w, h, y_stride, 511, 0, -EINVAL);
    reject(yuv.size(), size, w, h, y_stride, 513, 0, -EINVAL);
    reject(yuv.size(), size, w, h, SIZE_MAX, rgba_stride, 0, -EINVAL);
    reject(yuv.size(), size, w, h, y_stride, SIZE_MAX - 3, 0, -EINVAL);
    reject(yuv.size(), size, w, UINT32_MAX - 1, y_stride, rgba_stride, 0, -EINVAL);
    reject(yuv.size(), size, w - 1, h, y_stride, rgba_stride, 0, -EINVAL);
    reject(yuv.size(), size, w, h, y_stride, rgba_stride, 2, -EINVAL);
    reject(yuv.size() - 1, size, w, h, y_stride, rgba_stride, 0, -EINVAL);
    reject(yuv.size(), size - 1, w, h, y_stride, rgba_stride, 0, -ENOSPC);
    CHECK(result.required == size);
    CHECK(call(yuv.data(), yuv.size(), nullptr, 0, w, h, y_stride, rgba_stride,
               0, pts, result) == -ENOSPC);
    CHECK(result.required == size);
    CHECK(call(rgba.data() + 1, yuv.size(), rgba.data(), size, w, h, y_stride,
               rgba_stride, 0, pts, result) == -EINVAL);
    CHECK(!result.backend && !result.bytes && rgba == Bytes(size + 16, 0x5a));
  }

  CHECK(!CheckRgaFrame(yuv.data(), yuv.size(), rgba.data(), size, w, h,
                       y_stride, rgba_stride, RGA_NV12_TO_RGBA8888, pts, result));
  CHECK(!result.error && result.pts == pts && result.backend == backend);
  CHECK(!result.bytes && result.required == size);
  CHECK(rgba == Bytes(size + 16, 0x5a));
  CHECK(!ProcessRgaFrame(yuv.data(), yuv.size(), rgba.data(), size, w, h,
                         y_stride, rgba_stride, RGA_NV12_TO_RGBA8888, pts, result));
  CHECK(!result.error && result.backend == backend && result.pts == pts);
  CHECK(result.bytes == n * 4 && result.required == size && yuv == original);
  for (size_t y = 0; y < h; ++y) {
    auto row = rgba.data() + y * rgba_stride;
    for (size_t x = 0; x < w * 4; x += 4)
      CHECK(row[x] == 254 && !row[x + 1] && !row[x + 2] && row[x + 3] == 255);
    for (size_t i = w * 4; i < rgba_stride; ++i)
      CHECK(row[i] == 0x5a);
  }
  for (size_t i = size; i < rgba.size(); ++i)
    CHECK(rgba[i] == 0x5a);
  printf("public NV12-RGBA backend=%u bytes=%zu required=%zu pts=%lld "
         "pixels=8192 invalid_stride=-22 unchanged=%zu\n",
         result.backend, result.bytes, result.required,
         static_cast<long long>(result.pts), size);
  const auto pixels = rgba;
  Bytes back(yuv.size(), 0x5a);
  for (auto call : {CheckRgaFrame, ProcessRgaFrame}) {
    CHECK(!call(rgba.data(), size, back.data(), back.size(), w, h, rgba_stride,
                y_stride, RGA_RGBA8888_TO_NV12, -pts, result));
    CHECK(!result.error && result.backend == backend && result.pts == -pts);
    CHECK(rgba == pixels && result.required == back.size());
    if (call == CheckRgaFrame)
      CHECK(!result.bytes && back == Bytes(yuv.size(), 0x5a));
  }
  CHECK(result.bytes == n * 3 / 2);
  for (size_t i = 0; i < back.size(); ++i)
    CHECK(i % y_stride < w ? abs(int(back[i]) - yuv[i]) <= 3 : back[i] == 0x5a);
  printf("public RGBA-NV12 backend=%u bytes=%zu required=%zu pts=%lld\n",
         result.backend, result.bytes, result.required,
         static_cast<long long>(result.pts));
}

void DecodeBlue(const char *path) {
  std::ifstream file(path, std::ios::binary);
  CHECK(file);
  const Bytes jpeg(std::istreambuf_iterator<char>(file), {});
  Bytes decoded(128 * 96 * 3 / 2), pixels(128 * 96 * 4);
  JpegDecodeResult j = {};
  CHECK(!DecodeJpegToNv12(jpeg.data(), jpeg.size(), pts, decoded.data(),
                          decoded.size(), j));
  CHECK(j.backend == 2 && j.bytes == decoded.size() && j.pts == pts);
  RgaFrameResult r = {};
  CHECK(!ProcessRgaFrame(decoded.data(), j.bytes, pixels.data(), pixels.size(),
                         j.width, j.height, j.y_stride, j.width * 4,
                         RGA_NV12_TO_RGBA8888, j.pts, r));
  CHECK(r.backend == 2 && r.bytes == pixels.size() && r.pts == pts);
  for (size_t i = 0; i < pixels.size(); i += 4) {
    CHECK(pixels[i] < 100 && pixels[i + 1] > 65 && pixels[i + 1] < 140);
    CHECK(pixels[i + 2] > 200 && pixels[i + 3] == 255);
  }
  printf("JPEG backend=%u NV12=%zu RGA backend=%u RGBA=%zu pts=%lld\n",
         j.backend, j.bytes, r.backend, r.bytes, static_cast<long long>(r.pts));
}
} // namespace

int main(int argc, char **argv) {
  const bool device = argc == 2 && !strcmp(argv[1], "--device");
  CHECK(argc == 1 || device || (argc == 3 && !strcmp(argv[1], "--jpeg")));
  RoundTrip(device ? 1 : 2, w, w * 4);
  if (!device)
    RoundTrip(2, 144, 544);
  if (argc == 3)
    DecodeBlue(argv[2]);
#ifdef TEST_NO_JPEG
  JpegDecodeResult j = {};
  CHECK(DecodeJpegToNv12(nullptr, 0, pts, nullptr, 0, j) == -ENOSYS);
  CHECK(j.error == -ENOSYS && !j.backend && !j.bytes);
  puts("JPEG unavailable -ENOSYS");
#endif
}
