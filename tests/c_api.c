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

static void test_detection_attributes(void) {
  ALGO_MD_ATTR_S md = {0};
  ALGO_OD_ATTR_S od = {0};
  RECT_S roi = {0, 0, 640, 480};
  md.u32Width = od.u32Width = 640;
  md.u32Height = od.u32Height = 480;
  md.imageType = od.enImageType = IMAGE_TYPE_NV12;
  md.stRoiRects[0] = od.stRoiRects[0] = roi;
  md.u16RoiCnt = ALGO_MD_ROI_RET_MAX + 1;
  od.u16RoiCnt = ALGO_OD_ROI_RET_MAX + 1;
  CHECK(RK_MPI_ALGO_MD_CreateChn(0, &md) == -RK_ERR_ALGO_MD_ILLEGAL_PARAM);
  CHECK(RK_MPI_ALGO_OD_CreateChn(0, &od) == -RK_ERR_ALGO_OD_ILLEGAL_PARAM);
  md.u16RoiCnt = od.u16RoiCnt = 1;
  md.u16Sensitivity = od.u16Sensitivity = 101;
  CHECK(RK_MPI_ALGO_MD_CreateChn(0, &md) == -RK_ERR_ALGO_MD_ILLEGAL_PARAM);
  CHECK(RK_MPI_ALGO_OD_CreateChn(0, &od) == -RK_ERR_ALGO_OD_ILLEGAL_PARAM);
  md.u16Sensitivity = od.u16Sensitivity = 0;
  md.stRoiRects[0].s32X = -1;
  od.stRoiRects[0].u32Height = UINT_MAX;
  CHECK(RK_MPI_ALGO_MD_CreateChn(0, &md) == -RK_ERR_ALGO_MD_ILLEGAL_PARAM);
  CHECK(RK_MPI_ALGO_OD_CreateChn(0, &od) == -RK_ERR_ALGO_OD_ILLEGAL_PARAM);
  CHECK(RK_MPI_ALGO_MD_SetRegions(0, &roi, -1) == -RK_ERR_ALGO_MD_ILLEGAL_PARAM);
  CHECK(RK_MPI_ALGO_MD_SetRegions(0, NULL, 1) == -RK_ERR_ALGO_MD_ILLEGAL_PARAM);
  CHECK(RK_MPI_ALGO_MD_SetRegions(0, &roi, ALGO_MD_ROI_RET_MAX + 1) ==
        -RK_ERR_ALGO_MD_ILLEGAL_PARAM);
  CHECK(RK_MPI_ALGO_MD_EnableSwitch(0, RK_TRUE) != 0);
  CHECK(RK_MPI_ALGO_OD_EnableSwitch(0, RK_FALSE) != 0);
  CHECK(RK_MPI_ALGO_MD_DestroyChn(-1) == -RK_ERR_ALGO_MD_INVALID_CHNID);
  CHECK(RK_MPI_ALGO_OD_DestroyChn(-1) == -RK_ERR_ALGO_OD_INVALID_CHNID);
}

static void test_audio_attributes(void) {
  char device[] = "null";
  AI_CHN_ATTR_S ai = {device, RK_SAMPLE_FMT_S16, 1, 16000, 256, AI_LAYOUT_NORMAL};
  AO_CHN_ATTR_S ao = {device, RK_SAMPLE_FMT_S16, 1, 16000, 256};
  CHECK(RK_MPI_AI_SetChnAttr(0, NULL) != 0);
  CHECK(RK_MPI_AO_SetChnAttr(0, NULL) != 0);
  CHECK(RK_MPI_AI_GetVolume(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AO_GetVolume(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AI_SetTalkVqeAttr(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AI_GetTalkVqeAttr(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AI_SetRecordVqeAttr(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AI_GetRecordVqeAttr(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AO_SetVqeAttr(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AO_GetVqeAttr(0, NULL) == -RK_ERR_SYS_NULL_PTR);
  CHECK(RK_MPI_AO_EnableChn(0) == -RK_ERR_AO_NOTREADY);
  CHECK(!RK_MPI_AI_SetChnAttr(0, &ai));
  CHECK(!RK_MPI_AO_SetChnAttr(0, &ao));
  CHECK(RK_MPI_AI_SetChnAttr(0, &ai) == -RK_ERR_AI_BUSY);
  CHECK(RK_MPI_AO_SetChnAttr(0, &ao) == -RK_ERR_AO_BUSY);
#ifdef RKMEDIA_TEST_ALSA
  // Configuration must own the device name across API calls.
  device[0] = 'x';
  CHECK(!RK_MPI_AI_EnableChn(0));
  CHECK(!RK_MPI_AO_EnableChn(0));
  RK_S32 volume = 123456;
  CHECK(RK_MPI_AI_GetVolume(0, &volume) < 0 && volume == 123456);
  CHECK(RK_MPI_AO_GetVolume(0, &volume) < 0 && volume == 123456);
  AO_CHN_STATE_S status;
  CHECK(!RK_MPI_AO_QueryChnStat(0, &status));
  CHECK(status.u32ChnBusyNum + status.u32ChnFreeNum == status.u32ChnTotalNum);
  CHECK(!RK_MPI_AO_ClearChnBuf(0));
#ifndef AUDIO_ALGORITHM_ENABLE
  AI_TALKVQE_CONFIG_S talk = {0};
  AO_VQE_CONFIG_S play = {0};
  talk.u32OpenMask = 7;
  play.u32OpenMask = 3;
  CHECK(RK_MPI_AI_GetTalkVqeAttr(0, &talk) != 0 && talk.u32OpenMask == 7);
  CHECK(RK_MPI_AO_GetVqeAttr(0, &play) != 0 && play.u32OpenMask == 3);
#else
  AI_TALKVQE_CONFIG_S talk = {0};
  AI_RECORDVQE_CONFIG_S record = {0};
  AO_VQE_CONFIG_S play = {0};
  CHECK(RK_MPI_AI_EnableVqe(0) != 0 && RK_MPI_AO_EnableVqe(0) != 0);
  talk.s32FrameSample = 320;
  talk.s32WorkSampleRate = 16000;
  strcpy(talk.aParamFilePath, "capture.bin");
  CHECK(!RK_MPI_AI_SetTalkVqeAttr(0, &talk));
  memset(&talk, 0, sizeof(talk));
  CHECK(!RK_MPI_AI_GetTalkVqeAttr(0, &talk) && talk.s32FrameSample == 320 &&
        !strcmp(talk.aParamFilePath, "capture.bin"));
  CHECK(RK_MPI_AI_GetRecordVqeAttr(0, &record) != 0);
  record.stAnrConfig.fNoiseFactor = 0.98f;
  record.s32FrameSample = 321;
  CHECK(!RK_MPI_AI_SetRecordVqeAttr(0, &record));
  CHECK(RK_MPI_AI_EnableVqe(0) != 0);
  record.s32FrameSample = 160;
  CHECK(!RK_MPI_AI_SetRecordVqeAttr(0, &record));
  memset(&record, 0, sizeof(record));
  CHECK(!RK_MPI_AI_GetRecordVqeAttr(0, &record) &&
        record.stAnrConfig.fNoiseFactor == 0.98f &&
        record.s32FrameSample == 160);
  CHECK(RK_MPI_AI_GetTalkVqeAttr(0, &talk) != 0);
  play.s32FrameSample = 256;
  play.s32WorkSampleRate = 16000;
  strcpy(play.aParamFilePath, "playback.bin");
  CHECK(!RK_MPI_AO_SetVqeAttr(0, &play));
  memset(&play, 0, sizeof(play));
  CHECK(!RK_MPI_AO_GetVqeAttr(0, &play) && play.s32FrameSample == 256 &&
        !strcmp(play.aParamFilePath, "playback.bin"));
  CHECK(!RK_MPI_AI_DisableVqe(0) && !RK_MPI_AO_DisableVqe(0));
#endif
  CHECK(!RK_MPI_AI_StartStream(0));
  MEDIA_BUFFER frame = RK_MPI_SYS_GetMediaBuffer(RK_ID_AI, 0, 1000);
  CHECK(frame && RK_MPI_MB_GetSize(frame) == 512);
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_AO, 0, frame));
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
#endif
  CHECK(!RK_MPI_AI_DisableChn(0));
  CHECK(!RK_MPI_AO_DisableChn(0));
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
  test_detection_attributes();
  test_audio_attributes();
  test_buffers();
  return 0;
}
