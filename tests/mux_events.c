#include "check.h"
#include "rkmedia_api.h"

// Start notifications are synchronous. Calling the API from the callback
// must not deadlock or inadvertently destroy the delivering channel.
static MPP_CHN_S ch = {RK_ID_MUXER, 0, 0};

static void on_start(void *handle, void *data) {
  MUXER_EVENT_INFO_S *event = data;
  CHECK(event && event->enEvent == MUXER_EVENT_STREAM_START);
  ++*(int *)handle;
  CHECK(RK_MPI_MUXER_DisableChn(0) == -RK_ERR_MUXER_BUSY);
  CHECK(!RK_MPI_SYS_RegisterEventCb(&ch, NULL, NULL));
  CHECK(!RK_MPI_MUXER_StreamStop(0));
}

int main(void) {
  CHECK(!RK_MPI_SYS_Init());
  CHECK(RK_MPI_MUXER_StreamStart(0) == -RK_ERR_MUXER_NOTREADY);
  CHECK(RK_MPI_MUXER_StreamStop(0) == -RK_ERR_MUXER_NOTREADY);
  CHECK(RK_MPI_MUXER_DisableChn(-1) == -RK_ERR_MUXER_INVALID_CHNID);
  CHECK(RK_MPI_MUXER_ManualSplit(0, NULL) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  MUXER_CHN_ATTR_S attr = {0};
  attr.enMode = MUXER_MODE_SINGLE;
  attr.enType = MUXER_TYPE_MP4;
  attr.stVideoStreamParam = (MUXER_VIDEO_STREAM_PARAM_S){
      RK_CODEC_TYPE_H264, IMAGE_TYPE_NV12, 640, 480, 1000000, 30, 100, 40};
  CHECK(RK_MPI_MUXER_EnableChn(0, &attr) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  char path[] = "/dev/null";
  attr.pcOutputFile = path;
  MUXER_CHN_ATTR_S invalid = attr;
  invalid.stVideoStreamParam.u16Fps = 0;
  CHECK(RK_MPI_MUXER_EnableChn(0, &invalid) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  invalid = attr;
  invalid.stAudioStreamParam.u32Channels = 1;
  CHECK(RK_MPI_MUXER_EnableChn(0, &invalid) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  invalid = attr;
  invalid.stVideoStreamParam.enCodecType = RK_CODEC_TYPE_AAC;
  CHECK(RK_MPI_MUXER_EnableChn(0, &invalid) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  MUXER_MANUAL_SPLIT_ATTR_S split = {0};
  split.enManualType = MUXER_PRE_MANUAL_SPLIT;
  CHECK(RK_MPI_MUXER_ManualSplit(0, &split) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  split.stPreSplitAttr.u32DurationSec = (RK_U32)-1;
  CHECK(RK_MPI_MUXER_ManualSplit(0, &split) == -RK_ERR_MUXER_ILLEGAL_PARAM);
  for (int i = 0; i < 3; ++i) {
    int starts = 0;
    CHECK(!RK_MPI_MUXER_EnableChn(0, &attr));
    CHECK(RK_MPI_MUXER_EnableChn(0, &attr) == -RK_ERR_MUXER_EXIST);
    CHECK(!RK_MPI_SYS_RegisterEventCb(&ch, &starts, on_start));
    CHECK(!RK_MPI_MUXER_StreamStart(0));
    CHECK(starts == 1);
    CHECK(!RK_MPI_SYS_RegisterEventCb(&ch, &starts, on_start));
    CHECK(!RK_MPI_MUXER_StreamStart(0));
    CHECK(starts == 2);
    CHECK(!RK_MPI_MUXER_StreamStart(0));
    CHECK(starts == 2);
    CHECK(!RK_MPI_MUXER_StreamStop(0));
    CHECK(!RK_MPI_MUXER_DisableChn(0));
  }
  return 0;
}
