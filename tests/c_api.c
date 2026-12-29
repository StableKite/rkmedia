#include "check.h"
#include "rkmedia_api.h"
#include <limits.h>
#include <string.h>

static void test_channels(void) {
  CHECK(RK_MPI_SYS_Init() == 0);
  CHECK(RK_MPI_SYS_Init() != 0);
  CHECK(RK_MPI_SYS_UnBind(NULL, NULL) != 0);
  CHECK(RK_MPI_SYS_RegisterOutCb(NULL, NULL) != 0);
  CHECK(RK_MPI_SYS_RegisterEventCb(NULL, NULL, NULL) != 0);
  CHECK(RK_MPI_SYS_SendMediaBuffer(RK_ID_VENC, 0, NULL) != 0);
  CHECK(RK_MPI_SYS_GetMediaBuffer(RK_ID_AENC, AENC_MAX_CHN_NUM, 0) == NULL);
  CHECK(RK_MPI_SYS_GetMediaBuffer(RK_ID_VMIX, VMIX_MAX_DEV_NUM, 0) == NULL);
  CHECK(RK_MPI_VI_DisableChn(0, VI_MAX_CHN_NUM) != 0);
  CHECK(RK_MPI_RGA_DestroyChn(RGA_MAX_CHN_NUM) != 0);
  CHECK(RK_MPI_AO_DisableChn(AO_MAX_CHN_NUM) != 0);
  CHECK(RK_MPI_AI_DisableChn(AI_MAX_CHN_NUM) != 0);
  CHECK(RK_MPI_VMIX_DisableChn(VMIX_MAX_DEV_NUM, 0) != 0);
  CHECK(RK_MPI_VMIX_DisableChn(0, VMIX_MAX_CHN_NUM) != 0);
  VMIX_DEV_INFO_S vmix = {0};
  vmix.u16ChnCnt = VMIX_MAX_CHN_NUM + 1;
  CHECK(RK_MPI_VMIX_CreateDev(0, &vmix) != 0);
  MPP_CHN_S ch = {RK_ID_VI, 0, VI_MAX_CHN_NUM};
  MPP_CHN_S dst = {RK_ID_VENC, 0, 0};
  CHECK(RK_MPI_SYS_Bind(&ch, &dst) == -RK_ERR_SYS_ILLEGAL_PARAM);
  ch.s32ChnId = -1;
  CHECK(RK_MPI_SYS_UnBind(&ch, &dst) == -RK_ERR_SYS_ILLEGAL_PARAM);
  LOG_LEVEL_CONF_S conf = {0};
  conf.enModId = RK_ID_BUTT;
  CHECK(RK_MPI_LOG_GetLevelConf(&conf) != 0);
  CHECK(RK_MPI_LOG_SetLevelConf(&conf) != 0);
  CHECK(RK_MPI_LOG_GetLevelConf(NULL) != 0);
}

static void test_buffers(void) {
  CHECK(!RK_MPI_MB_Copy(NULL, RK_TRUE));
  MEDIA_BUFFER mb = RK_MPI_MB_CreateBuffer(64, RK_FALSE, 0);
  CHECK(mb && RK_MPI_MB_GetPtr(mb));
  CHECK(!RK_MPI_MB_SetSize(mb, 64));
  CHECK(RK_MPI_MB_SetSize(mb, 65) != 0 && RK_MPI_MB_GetSize(mb) == 64);
  MB_IMAGE_INFO_S info = {8, 8, 7, 8, IMAGE_TYPE_NV12};
  CHECK(!RK_MPI_MB_CreateImageBuffer(&info, RK_FALSE, 0));
  CHECK(!RK_MPI_MB_ConvertToImgBuffer(mb, &info));
  info.u32HorStride = 8;
  CHECK(!RK_MPI_MB_ConvertToImgBuffer(mb, &info));
  info.u32HorStride = UINT_MAX;
  CHECK(!RK_MPI_MB_CreateImageBuffer(&info, RK_FALSE, 0));
  CHECK(!RK_MPI_MB_ReleaseBuffer(mb));
  MB_POOL_PARAM_S params = {0};
  params.u32Cnt = 1;
  params.stImageInfo = (MB_IMAGE_INFO_S){16, 16, 16, 16, IMAGE_TYPE_NV12};
  MB_TYPE_E types[] = {MB_TYPE_IMAGE, MB_TYPE_VIDEO, MB_TYPE_H264};
  for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
    params.enMediaType = types[i];
    MEDIA_BUFFER_POOL pool = RK_MPI_MB_POOL_Create(&params);
    CHECK(pool);
    mb = RK_MPI_MB_POOL_GetBuffer(pool, RK_FALSE);
    CHECK(mb && !RK_MPI_MB_GetImageInfo(mb, &info));
    CHECK(info.u32Width == 16 && info.enImgType == IMAGE_TYPE_NV12);
    memset(RK_MPI_MB_GetPtr(mb), 37, 384);
    CHECK(!RK_MPI_MB_SetTimestamp(mb, 123));
    MEDIA_BUFFER copy = RK_MPI_MB_Copy(mb, RK_TRUE);
    CHECK(copy && RK_MPI_MB_GetPtr(copy) == RK_MPI_MB_GetPtr(mb));
    CHECK(!RK_MPI_MB_ReleaseBuffer(mb));
    CHECK(!RK_MPI_MB_POOL_GetBuffer(pool, RK_FALSE));
    CHECK(!RK_MPI_MB_POOL_Destroy(pool));
    CHECK(RK_MPI_MB_GetTimestamp(copy) == 123);
    CHECK(((unsigned char *)RK_MPI_MB_GetPtr(copy))[383] == 37);
    CHECK(!RK_MPI_MB_ReleaseBuffer(copy));
  }
  params.enMediaType = MB_TYPE_H265;
  params.u32Size = 128;
  memset(&params.stImageInfo, 0, sizeof(params.stImageInfo));
  MEDIA_BUFFER_POOL pool = RK_MPI_MB_POOL_Create(&params);
  CHECK(pool);
  mb = RK_MPI_MB_POOL_GetBuffer(pool, RK_FALSE);
  CHECK(mb && !RK_MPI_MB_SetSize(mb, 128));
  CHECK(RK_MPI_MB_SetSize(mb, 129) != 0);
  CHECK(!RK_MPI_MB_ReleaseBuffer(mb));
  CHECK(!RK_MPI_MB_POOL_Destroy(pool));
}

int main(void) {
  test_channels();
  test_buffers();
  return 0;
}
