#include "check.h"
#include "rkmedia_api.h"
#include <string.h>
#include <pthread.h>
#include <unistd.h>

static void *send_frames(void *buffer) {
  for (int i = 0; i < 8; ++i) {
    usleep(10000);
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, 0, buffer));
    MEDIA_BUFFER out = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, 0, 1000);
    CHECK(out && !RK_MPI_MB_ReleaseBuffer(out));
  }
  return NULL;
}

static void test_luma(MEDIA_BUFFER src) {
  RECT_S rect = {16, 8, 32, 32};
  VIDEO_REGION_INFO_S regions = {1, &rect};
  RK_U64 sum = 0;
  CHECK(RK_MPI_RGA_GetChnRegionLuma(0, &regions, &sum, 5) != 0);
  CHECK(!RK_MPI_MB_BeginCPUAccess(src, RK_FALSE));
  memset(RK_MPI_MB_GetPtr(src), 230, 128 * 64);
  CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_FALSE));
  pthread_t sender;
  CHECK(!pthread_create(&sender, NULL, send_frames, src));
  CHECK(!RK_MPI_RGA_GetChnRegionLuma(0, &regions, &sum, 1000));
  CHECK(sum == 230 * 32 * 32);
  CHECK(!pthread_join(sender, NULL));
}

static void round_trip(IMAGE_TYPE_E fmt, unsigned bytes) {
  RGA_ATTR_S attr = {0};
  attr.stImgIn = (RGA_INFO_S){fmt, 0, 0, 128, 64, 128, 64};
  attr.stImgOut = attr.stImgIn;
  attr.bEnBufPool = RK_TRUE;
  attr.u16BufPoolCnt = 3;
  CHECK(!RK_MPI_RGA_CreateChn(0, &attr));
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_RGA, 0, 1));
  CHECK(!RK_MPI_SYS_StartGetMediaBuffer(RK_ID_RGA, 0));
  MB_IMAGE_INFO_S info = {128, 64, 128, 64, fmt};
  MEDIA_BUFFER src = RK_MPI_MB_CreateImageBuffer(&info, RK_TRUE, 0);
  CHECK(src && RK_MPI_MB_GetFD(src) >= 0);
  CHECK(!RK_MPI_MB_SetSize(src, bytes));
  MEDIA_BUFFER held = NULL;
  for (int i = 0; i < 32; ++i) {
    CHECK(!RK_MPI_MB_BeginCPUAccess(src, RK_FALSE));
    unsigned char *data = RK_MPI_MB_GetPtr(src);
    for (unsigned j = 0; j < bytes; ++j)
      data[j] = (unsigned char)(j * 73 + i * 19);
    CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_FALSE));
    CHECK(!RK_MPI_MB_SetTimestamp(src, 1000 + i));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, 0, src));
    MEDIA_BUFFER dst = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, 0, 2000);
    CHECK(dst && RK_MPI_MB_GetFD(dst) >= 0);
    CHECK(RK_MPI_MB_GetTimestamp(dst) == (RK_U64)(1000 + i));
    CHECK(RK_MPI_MB_GetSize(dst) == bytes);
    CHECK(!RK_MPI_MB_BeginCPUAccess(src, RK_TRUE));
    CHECK(!RK_MPI_MB_BeginCPUAccess(dst, RK_TRUE));
    CHECK(!memcmp(data, RK_MPI_MB_GetPtr(dst), bytes));
    CHECK(!RK_MPI_MB_EndCPUAccess(dst, RK_TRUE));
    CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_TRUE));
    if (i == 31)
      held = RK_MPI_MB_Copy(dst, RK_TRUE);
    CHECK(!RK_MPI_MB_ReleaseBuffer(dst));
  }
  if (fmt == IMAGE_TYPE_NV12)
    test_luma(src);
  CHECK(!RK_MPI_RGA_DestroyChn(0));
  CHECK(held && !RK_MPI_MB_BeginCPUAccess(held, RK_TRUE));
  CHECK(*(unsigned char *)RK_MPI_MB_GetPtr(held) == (unsigned char)(31 * 19));
  CHECK(!RK_MPI_MB_EndCPUAccess(held, RK_TRUE));
  CHECK(!RK_MPI_MB_ReleaseBuffer(held));
  CHECK(!RK_MPI_MB_ReleaseBuffer(src));
  printf("32 frames matched, %u bytes per frame\n", bytes);
}

int main(void) {
  CHECK(!RK_MPI_SYS_Init());
  round_trip(IMAGE_TYPE_NV12, 128 * 64 * 3 / 2);
  round_trip(IMAGE_TYPE_RGB888, 128 * 64 * 3);
  return 0;
}
