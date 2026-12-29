#include "../examples/common/ssd_rga.h"
#include "check.h"
#include "rkmedia_api.h"

// Padded source with a constant coloured area and black padding. Verify that
// the padding is not scaled into the image and the tensor has no row gaps.
int main(void) {
  MB_IMAGE_INFO_S info = {1280, 720, 1312, 736, IMAGE_TYPE_NV12};
  MEDIA_BUFFER mb = RK_MPI_MB_CreateImageBuffer(&info, RK_TRUE, 0);
  CHECK(mb);
  const int fd = RK_MPI_MB_GetFD(mb);
  unsigned char *nv = RK_MPI_MB_GetPtr(mb);
  unsigned char *out = malloc(MODEL_BUFFER_BYTES);
  CHECK(fd >= 0 && nv && out);
  const int stride = info.u32HorStride;
  const int rows = info.u32VerStride;
  CHECK(!RK_MPI_MB_SetSize(mb, stride * rows * 3 / 2));
  CHECK(RK_MPI_MB_GetSize(mb) == (size_t)stride * rows * 3 / 2);
  CHECK(!RK_MPI_MB_BeginCPUAccess(mb, RK_FALSE));
  memset(nv, 16, stride * rows);
  memset(nv + stride * rows, 128, stride * rows / 2);
  for (int i = 0; i < 720; ++i)
    memset(nv + i * stride, 120, 1280);
  for (int i = 0; i < 360; ++i) {
    unsigned char *uv = nv + stride * (rows + i);
    for (int x = 0; x < 1280; x += 2) {
      uv[x] = 80;
      uv[x + 1] = 176;
    }
  }
  CHECK(!RK_MPI_MB_EndCPUAccess(mb, RK_FALSE));

  CHECK(ssd_preprocess(fd, NULL, 1280, 720, 1278, rows, out, 0) < 0);
  for (int bgr = 0; bgr <= 1; ++bgr) {
    for (int use_fd = 0; use_fd <= 1; ++use_fd) {
      memset(out, 0, MODEL_BUFFER_BYTES);
      CHECK(!ssd_preprocess(use_fd ? fd : -1, use_fd ? NULL : nv, 1280, 720,
                            stride, rows, out, bgr));
      for (int p = 0; p < MODEL_INPUT_BYTES; p += 3) {
        CHECK(abs(out[p + (bgr ? 2 : 0)] - 198) < 4);
        CHECK(abs(out[p + 1] - 101) < 4);
        CHECK(abs(out[p + (bgr ? 0 : 2)] - 24) < 4);
      }
    }
  }
  free(out);
  CHECK(!RK_MPI_MB_ReleaseBuffer(mb));
  puts("SSD RGA: padded NV12 to packed RGB/BGR, DMA-BUF and virtual address "
       "passed");
  return 0;
}
