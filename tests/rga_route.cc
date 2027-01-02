#include "check.h"
#include "../src/rkrga/dispatch.h"

#ifdef TEST_RGA_FLOW
#include "rkmedia_api.h"
#endif

#include <climits>
#include <cstring>

using namespace easymedia;

static void TestDispatch() {
  int operations = 0, checks = 0, conversions = 0;
  RgaBackend backend;
  auto software = [&](bool execute) {
    ++(execute ? conversions : checks);
    return 0;
  };
  for (int failure : {-EINVAL, -ENODEV, -ENOTSUP, -EIO}) {
    operations = 0;
    auto hardware = [&] {
      ++operations;
      return failure;
    };
    CHECK(!rga::Dispatch(0, false, backend, hardware, software));
    CHECK(backend == RgaBackend::Hardware && operations == 0);
    CHECK(rga::Dispatch(0, true, backend, hardware, software) == failure);
    CHECK(backend == RgaBackend::Hardware && operations == 1);
    CHECK(!checks && !conversions);
    if (failure == -EINVAL || failure == -EIO) {
      CHECK(rga::Dispatch(failure, true, backend, hardware, software) == failure);
      CHECK(backend == RgaBackend::Unselected && operations == 1);
      CHECK(!checks && !conversions);
    }
  }
  for (int capability : {-ENODEV, -ENOTSUP}) {
    checks = conversions = operations = 0;
    auto hardware = [&] { return ++operations; };
    CHECK(!rga::Dispatch(capability, false, backend, hardware, software));
    CHECK(!operations && checks == 1 && conversions == 0);
    CHECK(!rga::Dispatch(capability, true, backend, hardware, software));
    CHECK(backend == RgaBackend::Emulator);
    CHECK(!operations && checks == 2 && conversions == 1);
  }
  puts("hardware execution errors=4 software retries=0");
}

constexpr int w = 128, h = 64, n = w * h;
constexpr int64_t pts = 4398046511175LL;
static std::shared_ptr<ImageBuffer> Frame(PixelFormat format, int stride,
                                          int height = h) {
  const ImageInfo info = {format, w, h, stride, height};
  auto m = MediaBuffer::Alloc(CalPixFmtSize(info));
  CHECK(m && m->GetPtr());
  return std::make_shared<ImageBuffer>(*m, info);
}

static void TestConversion(RgaBackend expected, int stride) {
  auto src = Frame(PIX_FMT_NV12, stride);
  auto dst = Frame(PIX_FMT_ABGR8888, stride);
  const size_t size = dst->GetSize();
  auto in = static_cast<unsigned char *>(src->GetPtr());
  auto out = static_cast<unsigned char *>(dst->GetPtr());
  memset(in, 81, stride * h);
  for (int i = stride * h; i < stride * h * 3 / 2; i += 2) {
    in[i] = 90;
    in[i + 1] = 240;
  }
  memset(out, 0x5a, size);
  src->SetUSTimeStamp(pts);
  dst->SetUSTimeStamp(pts + 1);
  RgaFilter filter("rect=(0,0,128,64)->(0,0,128,64)\n");
  RgaBackend backend = expected;
  auto unchanged = [&] {
    CHECK(dst->GetValidSize() == size && dst->GetUSTimeStamp() == pts + 1);
    for (size_t i = 0; i < size; ++i)
      CHECK(out[i] == 0x5a);
  };
  auto reject = [&](int error) {
    CHECK(filter.Check(src, dst, backend) == error);
    CHECK(backend == RgaBackend::Unselected);
    CHECK(filter.ProcessWithBackend(src, dst, backend) == error);
    CHECK(backend == RgaBackend::Unselected);
    unchanged();
  };
  src->GetImageInfo().vir_width = w - 1;
  reject(-EINVAL);
  src->GetImageInfo().vir_width = stride;
  dst->GetImageInfo().vir_width = w - 1;
  reject(-EINVAL);
  dst->GetImageInfo().vir_width = stride;
  src->SetValidSize(src->GetSize() - 1);
  reject(-EINVAL);
  src->SetValidSize(src->GetSize());
  auto alias = std::make_shared<ImageBuffer>(*dst, src->GetImageInfo());
  CHECK(filter.ProcessWithBackend(alias, dst, backend) == -EINVAL);
  CHECK(backend == RgaBackend::Unselected);
  unchanged();
  if (expected == RgaBackend::Emulator) {
    // A failed DMA synchronization must not lead to an unchecked CPU write.
    src->SetFD(INT_MAX);
    CHECK(filter.ProcessWithBackend(src, dst, backend) == -EIO);
    CHECK(backend == RgaBackend::Emulator);
    src->SetFD(-1);
    unchanged();
    CHECK(!filter.Hide());
    reject(-ENOTSUP);
    CHECK(!filter.Show());
    auto padded = Frame(PIX_FMT_NV12, stride, h + 2);
    CHECK(filter.ProcessWithBackend(padded, dst, backend) == -ENOTSUP);
    CHECK(backend == RgaBackend::Unselected);
    unchanged();
  }
  CHECK(!filter.Check(src, dst, backend));
  CHECK(backend == expected);
  unchanged();
  fprintf(stderr, "stride=127 unchanged=%zu preflight=%d\n", size, int(backend));
  CHECK(!filter.ProcessWithBackend(src, dst, backend));
  CHECK(backend == expected);
  CHECK(dst->GetValidSize() == size && dst->GetUSTimeStamp() == pts);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < stride; ++x) {
      auto p = out + 4 * (y * stride + x);
      if (x >= w) {
        CHECK(p[0] == 0x5a && p[1] == 0x5a && p[2] == 0x5a && p[3] == 0x5a);
      } else if (backend == RgaBackend::Emulator) {
        CHECK(p[0] == 254 && !p[1] && !p[2] && p[3] == 255);
      } else {
        CHECK(p[0] >= 230 && p[1] < 25 && p[2] < 25 && p[3] == 255);
      }
    }
  }
  fprintf(stderr, "backend=%d stride=%d red=%d pts=%lld rgba=%u,%u,%u,%u\n",
          int(backend), stride, n, (long long)dst->GetUSTimeStamp(),
          out[0], out[1], out[2], out[3]);
  auto yuv = Frame(PIX_FMT_NV12, stride);
  CHECK(!filter.Check(dst, yuv, backend) && backend == expected);
  CHECK(!filter.ProcessWithBackend(dst, yuv, backend));
  CHECK(backend == expected && yuv->GetUSTimeStamp() == pts);
  auto back = static_cast<unsigned char *>(yuv->GetPtr());
  for (int y = 0; y < h * 3 / 2; ++y)
    for (int x = 0; x < w; ++x) {
      const auto i = y * stride + x;
      CHECK(abs(int(back[i]) - in[i]) <= 3);
    }
  std::shared_ptr<MediaBuffer> output = dst;
  CHECK(!filter.Process(src, output) && output == dst);
  std::vector<ImageBorder> lines;
  CHECK(!rga_blit(src, dst, lines, {}, nullptr));
}

#ifdef TEST_RGA_FLOW
static void TestChannel(bool device, RK_BOOL pool) {
  constexpr int ch = RGA_MAX_CHN_NUM - 1;
  RGA_ATTR_S attr = {};
  attr.stImgIn = {IMAGE_TYPE_NV12, 0, 0, w, h, w, h};
  attr.stImgOut = {IMAGE_TYPE_ABGR8888, 0, 0, w, h, w, h};
  attr.bEnBufPool = pool;
  attr.u16BufPoolCnt = 3;
  CHECK(!RK_MPI_RGA_CreateChn(ch, &attr));
  MB_IMAGE_INFO_S info = {w, h, w, h, IMAGE_TYPE_NV12};
  auto src = RK_MPI_MB_CreateImageBuffer(&info, device ? RK_TRUE : RK_FALSE, 0);
  CHECK(src && !RK_MPI_MB_BeginCPUAccess(src, RK_FALSE));
  auto in = static_cast<unsigned char *>(RK_MPI_MB_GetPtr(src));
  CHECK(in);
  memset(in, 81, n);
  for (int i = n; i < n * 3 / 2; i += 2) {
    in[i] = 90;
    in[i + 1] = 240;
  }
  CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_FALSE));
  CHECK(!RK_MPI_MB_SetTimestamp(src, pts));
  CHECK(!RK_MPI_MB_SetSize(src, n * 3 / 2));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, ch, src));
  auto dst = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, ch, 2000);
  CHECK(dst && RK_MPI_MB_GetSize(dst) == 4 * n);
  CHECK(RK_MPI_MB_GetTimestamp(dst) == pts);
  CHECK((RK_MPI_MB_GetFD(dst) >= 0) == device);
  CHECK(!RK_MPI_MB_BeginCPUAccess(dst, RK_TRUE));
  auto out = static_cast<unsigned char *>(RK_MPI_MB_GetPtr(dst));
  CHECK(out);
  for (int i = 0; i < 4 * n; i += 4)
    CHECK(out[i] == 254 && !out[i + 1] && !out[i + 2] && out[i + 3] == 255);
  CHECK(!RK_MPI_MB_EndCPUAccess(dst, RK_TRUE));
  CHECK(!RK_MPI_MB_ReleaseBuffer(dst));
  CHECK(!RK_MPI_MB_ReleaseBuffer(src));
  CHECK(!RK_MPI_RGA_DestroyChn(ch));
  fprintf(stderr, "RK_MPI_RGA pool=%d dma=%d pixels=%d\n", int(pool),
          int(device), n);
}
#endif

int main(int argc, char **argv) {
  TestDispatch();
  const bool device = argc == 2 && !strcmp(argv[1], "--device");
  CHECK(device || argc == 1);
  TestConversion(device ? RgaBackend::Hardware : RgaBackend::Emulator, w);
  if (!device)
    TestConversion(RgaBackend::Emulator, w + 16);
#ifdef TEST_RGA_FLOW
  CHECK(!RK_MPI_SYS_Init());
  TestChannel(device, RK_FALSE);
  TestChannel(device, RK_TRUE);
#endif
  return 0;
}
