#include "check.h"
#include "rkmedia_api.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <cstring>
#include <future>

namespace {
constexpr int ch = RGA_MAX_CHN_NUM - 1;
constexpr int width = 128, height = 64;

RGA_ATTR_S Config(IMAGE_TYPE_E format) {
  RGA_ATTR_S a = {};
  a.stImgIn = {format, 0, 0, width, height, width, height};
  a.stImgOut = a.stImgIn;
  a.bEnBufPool = RK_TRUE;
  a.u16BufPoolCnt = 3;
  return a;
}

void Geometry() {
  auto a = Config(IMAGE_TYPE_NV12);
  CHECK(!RK_MPI_RGA_CreateChn(ch, &a));
  RGA_ATTR_S result = {};
  CHECK(!RK_MPI_RGA_GetChnAttr(ch, &result));
  CHECK(result.stImgIn.imgType == IMAGE_TYPE_NV12);
  CHECK(result.stImgOut.u32HorStride == width);
  CHECK(result.stImgIn.u32VirStride == height);
  CHECK(result.bEnBufPool && result.u16BufPoolCnt == 3);
  CHECK(RK_MPI_RGA_GetChnAttr(ch, nullptr) != 0);
  CHECK(RK_MPI_RGA_SetChnAttr(ch, nullptr) != 0);
  a.stImgIn.u32Width = a.stImgIn.u32X = a.stImgOut.u32Width = 64;
  a.u16Rotaion = 90;
  CHECK(!RK_MPI_RGA_SetChnAttr(ch, &a));
  CHECK(!RK_MPI_RGA_GetChnAttr(ch, &result));
  CHECK(result.u16Rotaion == 90 && result.stImgIn.u32X == 64);
  a.stImgIn.u32Width = UINT_MAX;
  CHECK(RK_MPI_RGA_SetChnAttr(ch, &a) != 0);
  a = Config(IMAGE_TYPE_NV12);
  a.u16Rotaion = 17;
  CHECK(RK_MPI_RGA_SetChnAttr(ch, &a) != 0);
  CHECK(!RK_MPI_RGA_GetChnAttr(ch, &result));
  CHECK(result.u16Rotaion == 90 && result.stImgIn.u32Width == 64);
  CHECK(!RK_MPI_RGA_DestroyChn(ch));
  CHECK(RK_MPI_RGA_GetChnAttr(ch, &result) != 0);
  a = Config(IMAGE_TYPE_NV12);
  a.stImgOut.u32VirStride = height - 1;
  CHECK(RK_MPI_RGA_CreateChn(ch, &a) != 0);
}

void RotateCrop() {
  auto a = Config(IMAGE_TYPE_NV12);
  a.bEnBufPool = RK_FALSE;
  a.stImgIn = {IMAGE_TYPE_NV12, 0, 0, 256, 128, 256, 128};
  a.stImgOut = {IMAGE_TYPE_NV12, 0, 0, 128, 128, 128, 128};
  CHECK(!RK_MPI_RGA_CreateChn(ch, &a));
  RGA_ATTR_S next = {};
  next.stImgIn.u32X = next.stImgIn.u32Width = next.stImgIn.u32Height = 128;
  next.stImgOut.u32Width = next.stImgOut.u32Height = 128;
  next.u16Rotaion = 90;
  CHECK(!RK_MPI_RGA_SetChnAttr(ch, &next));
  MB_IMAGE_INFO_S image = {256, 128, 256, 128, IMAGE_TYPE_NV12};
  auto src = RK_MPI_MB_CreateImageBuffer(&image, RK_TRUE, 0);
  CHECK(src && !RK_MPI_MB_BeginCPUAccess(src, RK_FALSE));
  auto *data = static_cast<RK_U8 *>(RK_MPI_MB_GetPtr(src));
  CHECK(data);
  memset(data, 128, 256 * 128 * 3 / 2);
  for (int y = 0; y < 128; ++y)
    for (int x = 0; x < 128; ++x)
      data[y * 256 + 128 + x] = (x + 3 * y) % 211 + 16;
  CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_FALSE));
  CHECK(!RK_MPI_MB_SetSize(src, 256 * 128 * 3 / 2));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, ch, src));
  auto dst = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, ch, 2000);
  CHECK(dst && !RK_MPI_MB_BeginCPUAccess(dst, RK_TRUE));
  const auto *pixels = static_cast<const RK_U8 *>(RK_MPI_MB_GetPtr(dst));
  CHECK(pixels && RK_MPI_MB_GetSize(dst) == 128 * 128 * 3 / 2);
  for (int y = 0; y < 128; ++y)
    for (int x = 0; x < 128; ++x)
      CHECK(pixels[y * 128 + x] == (y + 3 * (127 - x)) % 211 + 16);
  CHECK(!RK_MPI_MB_EndCPUAccess(dst, RK_TRUE));
  CHECK(!RK_MPI_MB_ReleaseBuffer(dst));
  CHECK(!RK_MPI_MB_ReleaseBuffer(src));
  CHECK(!RK_MPI_RGA_DestroyChn(ch));
}

void MixerBindings() {
  constexpr int dev = VMIX_MAX_DEV_NUM - 1;
  const MPP_CHN_S input = {RK_ID_RGA, 0, ch};
  const MPP_CHN_S left = {RK_ID_VMIX, dev, 0};
  const MPP_CHN_S right = {RK_ID_VMIX, dev, 1};
  const MPP_CHN_S first = {RK_ID_RGA, 0, ch - 1};
  const MPP_CHN_S second = {RK_ID_RGA, 0, ch - 2};
  auto source = Config(IMAGE_TYPE_NV12);
  CHECK(!RK_MPI_RGA_CreateChn(ch, &source));
  auto sink = source;
  sink.stImgIn.u32Width = sink.stImgIn.u32HorStride = width * 2;
  sink.stImgOut = sink.stImgIn;
  CHECK(!RK_MPI_RGA_CreateChn(first.s32ChnId, &sink));
  CHECK(!RK_MPI_RGA_CreateChn(second.s32ChnId, &sink));
  CHECK(RK_MPI_SYS_Bind(&left, &first) == -RK_ERR_SYS_NOTREADY);
  VMIX_DEV_INFO_S cfg = {};
  cfg.enImgType = IMAGE_TYPE_NV12;
  cfg.u32ImgWidth = width * 2;
  cfg.u32ImgHeight = height;
  cfg.u16ChnCnt = 2;
  cfg.u16Fps = 30;
  cfg.bEnBufPool = RK_TRUE;
  cfg.u16BufPoolCnt = 4;
  for (int i = 0; i < 2; ++i) {
    cfg.stChnInfo[i].stInRect = {0, 0, width, height};
    cfg.stChnInfo[i].stOutRect = {i * width, 0, width, height};
  }
  CHECK(!RK_MPI_VMIX_CreateDev(dev, &cfg));
  CHECK(!RK_MPI_SYS_Bind(&left, &first));
  CHECK(RK_MPI_VMIX_DestroyDev(dev) == -RK_ERR_VMIX_BUSY);
  CHECK(!RK_MPI_VMIX_EnableChn(dev, 0));
  CHECK(!RK_MPI_VMIX_EnableChn(dev, 1));
  CHECK(!RK_MPI_SYS_Bind(&input, &left));
  CHECK(!RK_MPI_SYS_Bind(&input, &right));
  CHECK(!RK_MPI_SYS_Bind(&left, &second));
  CHECK(!RK_MPI_SYS_UnBind(&left, &first));
  CHECK(RK_MPI_SYS_UnBind(&left, &first) != 0);
  CHECK(RK_MPI_VMIX_DisableChn(dev, 0) == -RK_ERR_VMIX_BUSY);
  CHECK(!RK_MPI_RGA_DestroyChn(first.s32ChnId));

  for (int pass = 0; pass < 2; ++pass) {
    const int value = pass ? 192 : 64;
    if (pass)
      CHECK(!RK_MPI_SYS_UnBind(&input, &left));
    MB_IMAGE_INFO_S image = {width, height, width, height, IMAGE_TYPE_NV12};
    auto frame = RK_MPI_MB_CreateImageBuffer(&image, RK_TRUE, 0);
    CHECK(frame && !RK_MPI_MB_BeginCPUAccess(frame, RK_FALSE));
    auto *pixels = static_cast<unsigned char *>(RK_MPI_MB_GetPtr(frame));
    CHECK(pixels);
    memset(pixels, value, width * height);
    memset(pixels + width * height, 128, width * height / 2);
    CHECK(!RK_MPI_MB_EndCPUAccess(frame, RK_FALSE));
    CHECK(!RK_MPI_MB_SetSize(frame, width * height * 3 / 2));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, ch, frame));
    CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
    bool matched = false;
    for (int i = 0; i < 12 && !matched; ++i) {
      auto out = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, second.s32ChnId, 1500);
      CHECK(out && !RK_MPI_MB_BeginCPUAccess(out, RK_TRUE));
      auto *data = static_cast<unsigned char *>(RK_MPI_MB_GetPtr(out));
      CHECK(data && RK_MPI_MB_GetSize(out) == width * height * 3);
      matched = true;
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < 2 * width; ++x)
          if (data[y * width * 2 + x] != (x < width ? 64 : value))
            matched = false;
      CHECK(!RK_MPI_MB_EndCPUAccess(out, RK_TRUE));
      CHECK(!RK_MPI_MB_ReleaseBuffer(out));
    }
    CHECK(matched);
    fprintf(stderr, "Mixer route left=64 right=%d, all Y samples verified\n", value);
  }
  CHECK(!RK_MPI_SYS_UnBind(&input, &right));
  CHECK(!RK_MPI_SYS_UnBind(&left, &second));
  CHECK(!RK_MPI_RGA_DestroyChn(second.s32ChnId));
  CHECK(!RK_MPI_RGA_DestroyChn(ch));
  CHECK(!RK_MPI_VMIX_DisableChn(dev, 1));
  CHECK(!RK_MPI_VMIX_DisableChn(dev, 0));
  CHECK(!RK_MPI_VMIX_DestroyDev(dev));
}

void Mixer() {
  constexpr int dev = VMIX_MAX_DEV_NUM - 1;
  VMIX_DEV_INFO_S cfg = {};
  cfg.enImgType = IMAGE_TYPE_NV12;
  cfg.u32ImgWidth = 256;
  cfg.u32ImgHeight = 128;
  cfg.u16ChnCnt = 2;
  cfg.u16Fps = 30;
  cfg.bEnBufPool = RK_TRUE;
  cfg.u16BufPoolCnt = 4;
  for (int i = 0; i < 2; ++i) {
    cfg.stChnInfo[i].stInRect = {0, 0, 128, 128};
    cfg.stChnInfo[i].stOutRect = {i * 128, 0, 128, 128};
  }
  CHECK(!RK_MPI_VMIX_CreateDev(dev, &cfg));
  for (int i = 0; i < 2; ++i) {
    CHECK(!RK_MPI_VMIX_EnableChn(dev, i));
    MB_IMAGE_INFO_S image = {128, 128, 128, 128, IMAGE_TYPE_NV12};
    auto src = RK_MPI_MB_CreateImageBuffer(&image, RK_TRUE, 0);
    CHECK(src && !RK_MPI_MB_BeginCPUAccess(src, RK_FALSE));
    auto *data = static_cast<unsigned char *>(RK_MPI_MB_GetPtr(src));
    CHECK(data);
    memset(data, i ? 192 : 64, 128 * 128);
    memset(data + 128 * 128, 128, 128 * 64);
    CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_FALSE));
    CHECK(!RK_MPI_MB_SetSize(src, 128 * 128 * 3 / 2));
    CHECK(!RK_MPI_SYS_DevSendMediaBuffer(RK_ID_VMIX, dev, i, src));
    CHECK(!RK_MPI_MB_ReleaseBuffer(src));
  }
  RECT_S rect = {0, 0, 128, 128};
  VIDEO_REGION_INFO_S region = {1, &rect};
  RK_U64 sum = 0;
  for (int i = 0; i < 2; ++i) {
    CHECK(!RK_MPI_VMIX_GetChnRegionLuma(dev, i, &region, &sum, 1500));
    CHECK(sum == (i ? 192u : 64u) * 128 * 128);
  }
  rect.u32Width = 256;
  CHECK(!RK_MPI_VMIX_GetRegionLuma(dev, &region, &sum, 1500));
  CHECK(sum == (64 + 192) * 128 * 128);
  auto out = RK_MPI_SYS_GetMediaBuffer(RK_ID_VMIX, dev, 1500);
  CHECK(out && !RK_MPI_MB_BeginCPUAccess(out, RK_TRUE));
  const auto *pixels = static_cast<const RK_U8 *>(RK_MPI_MB_GetPtr(out));
  CHECK(pixels && RK_MPI_MB_GetSize(out) == 256 * 128 * 3 / 2);
  for (int y = 0; y < 128; ++y)
    for (int x = 0; x < 256; ++x)
      CHECK(pixels[y * 256 + x] == (x < 128 ? 64 : 192));
  CHECK(!RK_MPI_MB_EndCPUAccess(out, RK_TRUE));
  CHECK(!RK_MPI_MB_ReleaseBuffer(out));
  CHECK(!RK_MPI_VMIX_DisableChn(dev, 1));
  // One frame can already be in flight. All subsequent frames must have
  // a black right half, even when the pool recycles a previous composite.
  for (int i = 0; i < 6; ++i) {
    CHECK(!RK_MPI_VMIX_GetRegionLuma(dev, &region, &sum, 1500));
    if (i)
      CHECK(sum == (64 + 16) * 128 * 128);
  }
  CHECK(!RK_MPI_VMIX_DisableChn(dev, 0));
  CHECK(!RK_MPI_VMIX_DestroyDev(dev));
}

void CancelLuma() {
  auto attr = Config(IMAGE_TYPE_NV12);
  CHECK(!RK_MPI_RGA_CreateChn(ch, &attr));
  RECT_S invalid = {0, 0, UINT_MAX, 32};
  VIDEO_REGION_INFO_S bad = {1, &invalid};
  RK_U64 result = 0;
  CHECK(RK_MPI_RGA_GetChnRegionLuma(ch, &bad, &result, 50) != 0);
  std::promise<void> entered;
  auto request = std::async(std::launch::async, [&] {
    RECT_S rect = {0, 0, 32, 32};
    VIDEO_REGION_INFO_S regions = {1, &rect};
    RK_U64 sum = 0;
    entered.set_value();
    return RK_MPI_RGA_GetChnRegionLuma(ch, &regions, &sum, -1);
  });
  entered.get_future().wait();
  CHECK(request.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout);
  CHECK(!RK_MPI_RGA_DestroyChn(ch));
  CHECK(request.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(request.get() != 0);
}

std::atomic<int> callbacks{0};
void Output(MEDIA_BUFFER frame) {
  RGA_ATTR_S attr = {};
  CHECK(!RK_MPI_RGA_GetChnAttr(ch, &attr));
  CHECK(RK_MPI_RGA_DestroyChn(ch) == -RK_ERR_RGA_BUSY);
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
  ++callbacks;
}

void Overlay() {
  auto attr = Config(IMAGE_TYPE_RGB888);
  CHECK(!RK_MPI_RGA_CreateChn(ch, &attr));
  OSD_REGION_INFO_S info = {REGION_ID_1, 0, 0, 32, 32, 0, 1};
  COVER_INFO_S cover = {PIXEL_FORMAT_ARGB_8888, 0xffffffffu};
  CHECK(RK_MPI_RGA_RGN_SetCover(ch, &info, nullptr) != 0);
  CHECK(!RK_MPI_RGA_RGN_SetCover(ch, &info, &cover));
  info.enRegionId = REGION_ID_7;
  info.u32PosX = 64;
  RK_U32 pixels[32 * 32];
  memset(pixels, 255, sizeof(pixels));
  BITMAP_S bitmap = {PIXEL_FORMAT_ARGB_8888, 16, 32, pixels};
  CHECK(RK_MPI_RGA_RGN_SetBitMap(ch, &info, &bitmap) != 0);
  bitmap.u32Width = 32;
  CHECK(!RK_MPI_RGA_RGN_SetBitMap(ch, &info, &bitmap));
  memset(pixels, 0, sizeof(pixels));
  MB_IMAGE_INFO_S image = {width, height, width, height, IMAGE_TYPE_RGB888};
  auto in = RK_MPI_MB_CreateImageBuffer(&image, RK_TRUE, 0);
  CHECK(in && !RK_MPI_MB_BeginCPUAccess(in, RK_FALSE));
  auto *src = static_cast<RK_U8 *>(RK_MPI_MB_GetPtr(in));
  CHECK(src);
  for (int i = 0; i < width * height * 3; ++i)
    src[i] = 1 + i % 251;
  CHECK(!RK_MPI_MB_EndCPUAccess(in, RK_FALSE));
  CHECK(!RK_MPI_MB_SetSize(in, width * height * 3));
  for (int pass = 0; pass < 2; ++pass) {
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, ch, in));
    auto out = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, ch, 2000);
    CHECK(out && !RK_MPI_MB_BeginCPUAccess(out, RK_TRUE));
    const auto *p = static_cast<const RK_U8 *>(RK_MPI_MB_GetPtr(out));
    CHECK(p && RK_MPI_MB_GetSize(out) == width * height * 3);
    fprintf(stderr, "RGB pass %d at x=0/32/64/96: %u %u %u %u\n", pass,
            p[0], p[96], p[192], p[288]);
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < width; ++x) {
        bool white = !pass && y < 32 && (x < 32 || (x >= 64 && x < 96));
        for (int c = 0; c < 3; ++c)
          CHECK(p[(y * width + x) * 3 + c] ==
                (white ? 255 : 1 + ((y * width + x) * 3 + c) % 251));
      }
    CHECK(!RK_MPI_MB_EndCPUAccess(out, RK_TRUE));
    CHECK(!RK_MPI_MB_ReleaseBuffer(out));
    info.u8Enable = 0;
    info.enRegionId = REGION_ID_7;
    CHECK(!RK_MPI_RGA_RGN_SetBitMap(ch, &info, nullptr));
    info.enRegionId = REGION_ID_1;
    CHECK(!RK_MPI_RGA_RGN_SetCover(ch, &info, nullptr));
  }
  MPP_CHN_S channel = {RK_ID_RGA, 0, ch};
  CHECK(!RK_MPI_SYS_RegisterOutCb(&channel, Output));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, ch, in));
  CHECK(callbacks == 1);
  CHECK(!RK_MPI_MB_ReleaseBuffer(in));
  CHECK(!RK_MPI_RGA_DestroyChn(ch));
}
} // namespace

int main() {
  CHECK(!RK_MPI_SYS_Init());
  Geometry();
  RotateCrop();
  Mixer();
  MixerBindings();
  CancelLuma();
  Overlay();
  RK_MPI_SYS_DumpChn(RK_ID_RGA);
}
