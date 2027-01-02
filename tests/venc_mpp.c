#include "check.h"
#include "rkmedia_api.h"

#include <poll.h>
#include <string.h>

enum { width = 320, height = 240, frames = 12 };

static int file_name(void *user, char *out, RK_U32 id) {
  CHECK(id == 17 && user && out);
  CHECK(RK_MPI_MUXER_DisableChn(MUXER_MAX_CHN_NUM - 1) == -RK_ERR_MUXER_BUSY);
  int n = snprintf(out, MUXER_FILE_NAME_LEN, "%s", (const char *)user);
  CHECK(n > 0 && n < MUXER_FILE_NAME_LEN);
  return 0;
}

// Verify MPP packets with an independent software decoder through the C API.
static void round_trip(CODEC_TYPE_E codec, char *recording, int callback) {
  const int enc = VENC_MAX_CHN_NUM - 1, dec = VDEC_MAX_CHN_NUM - 1;
  const int video = codec == RK_CODEC_TYPE_H264 || codec == RK_CODEC_TYPE_H265;
  fprintf(stderr, "RKMedia C channel, codec %d\n", codec);
  VENC_CHN_ATTR_S attr = {0};
  attr.stVencAttr.enType = codec;
  attr.stVencAttr.imageType = IMAGE_TYPE_NV12;
  attr.stVencAttr.u32PicWidth = attr.stVencAttr.u32VirWidth = width;
  attr.stVencAttr.u32PicHeight = attr.stVencAttr.u32VirHeight = height;
  if (codec == RK_CODEC_TYPE_H264) {
    attr.stVencAttr.u32Profile = 100;
    attr.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
    attr.stRcAttr.stH264Cbr = (VENC_H264_CBR_S){12, 25, 1, 25, 1, 500000};
  } else if (codec == RK_CODEC_TYPE_H265) {
    attr.stRcAttr.enRcMode = VENC_RC_MODE_H265CBR;
    attr.stRcAttr.stH265Cbr = (VENC_H265_CBR_S){12, 25, 1, 25, 1, 500000};
  } else if (codec == RK_CODEC_TYPE_MJPEG) {
    attr.stRcAttr.enRcMode = VENC_RC_MODE_MJPEGCBR;
    attr.stRcAttr.stMjpegCbr = (VENC_MJPEG_CBR_S){25, 1, 25, 1, 2000000};
  }
  CHECK(!RK_MPI_VENC_CreateChn(enc, &attr));
  const MPP_CHN_S source = {RK_ID_VENC, 0, enc};
  const MUXER_CHN_S track = {RK_ID_MUXER, MUXER_CHN_TYPE_VIDEO,
                             MUXER_MAX_CHN_NUM - 1};
  if (recording) {
    MUXER_CHN_ATTR_S mux = {0};
    mux.enType = MUXER_TYPE_MP4;
    if (callback) {
      mux.u32MuxerId = 17;
      mux.enMode = MUXER_MODE_AUTOSPLIT;
      mux.stSplitAttr.enSplitType = MUXER_SPLIT_TYPE_TIME;
      mux.stSplitAttr.u32TimeLenSec = 10;
      mux.stSplitAttr.enSplitNameType = MUXER_SPLIT_NAME_TYPE_CALLBACK;
      mux.stSplitAttr.stNameCallBackAttr.pcbRequestFileNames = file_name;
      mux.stSplitAttr.stNameCallBackAttr.pCallBackHandle = recording;
    } else {
      mux.enMode = MUXER_MODE_SINGLE;
      mux.pcOutputFile = recording;
    }
    mux.stVideoStreamParam = (MUXER_VIDEO_STREAM_PARAM_S){
        codec, IMAGE_TYPE_NV12, width, height, 500000, 25, 100, 40};
    CHECK(!RK_MPI_MUXER_EnableChn(track.s32ChnId, &mux));
    CHECK(!RK_MPI_SYS_StartGetMediaBuffer(RK_ID_VENC, enc));
    CHECK(!RK_MPI_MUXER_Bind(&source, &track));
    CHECK(RK_MPI_MUXER_Bind(&source, &track) == -RK_ERR_MUXER_EXIST);
    CHECK(RK_MPI_MUXER_DisableChn(track.s32ChnId) == -RK_ERR_MUXER_BUSY);
    CHECK(RK_MPI_VENC_DestroyChn(enc) == -RK_ERR_VENC_BUSY);
    CHECK(!RK_MPI_MUXER_StreamStart(track.s32ChnId));
  }
  VDEC_CHN_ATTR_S decoder = {0};
  decoder.enCodecType = codec;
  decoder.enDecodecMode = VIDEO_DECODEC_SOFTWARE;
  decoder.enMode = VIDEO_MODE_FRAME;
  CHECK(!RK_MPI_VDEC_CreateChn(dec, &decoder));
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_VDEC, dec, frames));
  struct pollfd ready = {RK_MPI_VENC_GetFd(enc), POLLIN, 0};
  CHECK(ready.fd >= 0);
  for (int i = 0; i < frames; ++i) {
    if (i == frames / 2 && video) {
      CHECK(!RK_MPI_VENC_SetBitrate(enc, 600000, 0, 0));
      CHECK(!RK_MPI_VENC_RequestIDR(enc, RK_TRUE));
    }
    MB_IMAGE_INFO_S info = {width, height, width, height, IMAGE_TYPE_NV12};
    MEDIA_BUFFER in = RK_MPI_MB_CreateImageBuffer(&info, RK_TRUE, 0);
    CHECK(in && RK_MPI_MB_GetFD(in) >= 0);
    CHECK(!RK_MPI_MB_BeginCPUAccess(in, RK_FALSE));
    unsigned char *p = RK_MPI_MB_GetPtr(in);
    CHECK(p);
    memset(p, 32 + 12 * i, width * height);
    memset(p + width * height, 128, width * height / 2);
    CHECK(!RK_MPI_MB_EndCPUAccess(in, RK_FALSE));
    CHECK(!RK_MPI_MB_SetSize(in, width * height * 3 / 2));
    RK_U64 pts = 40000ULL * (i + 1);
    CHECK(!RK_MPI_MB_SetTimestamp(in, pts));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VENC, enc, in));
    CHECK(!RK_MPI_MB_ReleaseBuffer(in));
    CHECK(poll(&ready, 1, 3000) == 1 && (ready.revents & POLLIN));
    MEDIA_BUFFER packet = RK_MPI_SYS_GetMediaBuffer(RK_ID_VENC, enc, 0);
    CHECK(packet && RK_MPI_MB_GetSize(packet) > 0);
    CHECK(RK_MPI_MB_GetTimestamp(packet) == pts);
    CHECK(RK_MPI_MB_GetChannelID(packet) == enc);
    if (video && (i == 0 || i == frames / 2))
      CHECK(RK_MPI_MB_GetFlag(packet) == VENC_NALU_IDRSLICE);
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VDEC, dec, packet));
    CHECK(!RK_MPI_MB_ReleaseBuffer(packet));
  }
  MEDIA_BUFFER end = RK_MPI_MB_CreateBuffer(1, RK_FALSE, 0);
  CHECK(end && !RK_MPI_MB_SetSize(end, 0));
  CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VDEC, dec, end));
  CHECK(!RK_MPI_MB_ReleaseBuffer(end));
  for (int i = 0; i < frames; ++i) {
    MEDIA_BUFFER image = RK_MPI_SYS_GetMediaBuffer(RK_ID_VDEC, dec, 2000);
    CHECK(image && RK_MPI_MB_GetTimestamp(image) == 40000ULL * (i + 1));
    MB_IMAGE_INFO_S info = {0};
    CHECK(!RK_MPI_MB_GetImageInfo(image, &info));
    CHECK(info.u32Width == width && info.u32Height == height);
    CHECK(info.enImgType == IMAGE_TYPE_YUV420P);
    CHECK(!RK_MPI_MB_BeginCPUAccess(image, RK_TRUE));
    const unsigned char *bytes = RK_MPI_MB_GetPtr(image);
    CHECK(bytes && RK_MPI_MB_GetSize(image) == width * height * 3 / 2);
    for (int j = 0; j < width * height; ++j)
      CHECK(abs(bytes[j] - (32 + 12 * i)) < 5);
    CHECK(!RK_MPI_MB_EndCPUAccess(image, RK_TRUE));
    CHECK(!RK_MPI_MB_ReleaseBuffer(image));
  }
  CHECK(!RK_MPI_VDEC_DestroyChn(dec));
  if (recording) {
    CHECK(!RK_MPI_MUXER_UnBind(&source, &track));
    CHECK(RK_MPI_MUXER_UnBind(&source, &track) == -RK_ERR_MUXER_NOTREADY);
    CHECK(!RK_MPI_MUXER_StreamStop(track.s32ChnId));
    CHECK(!RK_MPI_MUXER_DisableChn(track.s32ChnId));
  }
  CHECK(!RK_MPI_VENC_DestroyChn(enc));
}

int main(int argc, char **argv) {
  CHECK(argc == 1 || argc == 2 || (argc == 3 && !strcmp(argv[2], "--callback")));
  CHECK(!RK_MPI_SYS_Init());
  round_trip(RK_CODEC_TYPE_H264, argc >= 2 ? argv[1] : NULL, argc == 3);
  if (argc == 1) {
    round_trip(RK_CODEC_TYPE_H265, NULL, 0);
    round_trip(RK_CODEC_TYPE_JPEG, NULL, 0);
    round_trip(RK_CODEC_TYPE_MJPEG, NULL, 0);
  }
  return 0;
}
