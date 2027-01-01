#include "check.h"
#include "rkmedia_api.h"

#include <poll.h>
#include <string.h>

static void check_audio(CODEC_TYPE_E codec) {
  AENC_CHN_ATTR_S enc = {0};
  ADEC_CHN_ATTR_S dec = {0};
  enc.enCodecType = dec.enCodecType = codec;
  enc.u32Bitrate = 64000;
  if (codec == RK_CODEC_TYPE_G711A) {
    enc.stAencG711A = (AENC_ATTR_G711A_S){1, 8000, 160};
    dec.stAdecG711A = (ADEC_ATTR_G711A_S){1, 8000};
  } else {
    enc.stAencG711U = (AENC_ATTR_G711U_S){1, 8000, 160};
    dec.stAdecG711U = (ADEC_ATTR_G711U_S){1, 8000};
  }
  CHECK(RK_MPI_AENC_CreateChn(0, &enc) == 0);
  CHECK(RK_MPI_ADEC_CreateChn(0, &dec) == 0);
  CHECK(RK_MPI_AENC_CreateChn(0, &enc) == -RK_ERR_AENC_BUSY);
  CHECK(RK_MPI_ADEC_CreateChn(0, &dec) == -RK_ERR_ADEC_BUSY);
  struct pollfd fd = {RK_MPI_AENC_GetFd(0), POLLIN, 0};
  CHECK(fd.fd >= 0);
  MB_POOL_PARAM_S params = {0};
  params.enMediaType = MB_TYPE_AUDIO;
  params.u32Cnt = 1;
  params.u32Size = 320;
  MEDIA_BUFFER_POOL pool = RK_MPI_MB_POOL_Create(&params);
  CHECK(pool);
  for (int i = 0; i < 3; ++i) {
    MEDIA_BUFFER in;
    if (!i)
      in = RK_MPI_MB_CreateAudioBuffer(320, RK_FALSE);
    else if (i == 1)
      in = RK_MPI_MB_ConvertToAudBuffer(
          RK_MPI_MB_CreateBuffer(320, RK_FALSE, 0));
    else
      in = RK_MPI_MB_POOL_GetBuffer(pool, RK_FALSE);
    CHECK(in && RK_MPI_MB_GetPtr(in));
    memset(RK_MPI_MB_GetPtr(in), 0, 320);
    RK_U64 ts = 10000000000ULL + 20000 * i;
    CHECK(!RK_MPI_MB_SetSize(in, 320));
    CHECK(!RK_MPI_MB_SetTimestamp(in, ts));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_AENC, 0, in));
    CHECK(!RK_MPI_MB_ReleaseBuffer(in));
    CHECK(poll(&fd, 1, 3000) == 1 && (fd.revents & POLLIN));
    MEDIA_BUFFER packet = RK_MPI_SYS_GetMediaBuffer(RK_ID_AENC, 0, 3000);
    CHECK(packet && RK_MPI_MB_GetSize(packet) == 160);
    CHECK(RK_MPI_MB_GetModeID(packet) == RK_ID_AENC);
    CHECK(RK_MPI_MB_GetTimestamp(packet) == ts);
    CHECK(!poll(&fd, 1, 0));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_ADEC, 0, packet));
    MEDIA_BUFFER pcm = RK_MPI_SYS_GetMediaBuffer(RK_ID_ADEC, 0, 3000);
    CHECK(pcm && RK_MPI_MB_GetSize(pcm) == 320);
    CHECK(RK_MPI_MB_GetTimestamp(pcm) == ts);
    CHECK(RK_MPI_MB_GetModeID(pcm) == RK_ID_ADEC);
    CHECK(RK_MPI_MB_GetChannelID(pcm) == 0);
    const short *samples = RK_MPI_MB_GetPtr(pcm);
    CHECK(samples);
    for (int j = 0; j < 160; ++j)
      CHECK(abs(samples[j]) <= 8);
    CHECK(!RK_MPI_MB_ReleaseBuffer(packet));
    CHECK(!RK_MPI_MB_ReleaseBuffer(pcm));
  }
  CHECK(!RK_MPI_MB_POOL_Destroy(pool));
  // Stop must clear the readiness notification for a packet left unread.
  MEDIA_BUFFER pending = RK_MPI_MB_CreateAudioBuffer(320, RK_FALSE);
  CHECK(pending && RK_MPI_MB_GetPtr(pending));
  memset(RK_MPI_MB_GetPtr(pending), 0, 320);
  CHECK(!RK_MPI_MB_SetSize(pending, 320));
  CHECK(!RK_MPI_MB_SetTimestamp(pending, 10000060000ULL));
  CHECK(!RK_MPI_SYS_DevSendMediaBuffer(RK_ID_AENC, 0, 0, pending));
  CHECK(!RK_MPI_MB_ReleaseBuffer(pending));
  CHECK(poll(&fd, 1, 3000) == 1 && (fd.revents & POLLIN));
  CHECK(!RK_MPI_SYS_StopGetMediaBuffer(RK_ID_AENC, 0));
  CHECK(!poll(&fd, 1, 0));
  CHECK(!RK_MPI_SYS_StartGetMediaBuffer(RK_ID_AENC, 0));
  CHECK(!RK_MPI_SYS_GetMediaBuffer(RK_ID_AENC, 0, 0));
  CHECK(!RK_MPI_AENC_DestroyChn(0));
  CHECK(RK_MPI_SYS_StopGetMediaBuffer(RK_ID_AENC, 0) < 0);
  CHECK(!RK_MPI_ADEC_DestroyChn(0));
  CHECK(RK_MPI_AENC_GetFd(0) < 0);
}

int main(void) {
  CHECK(!RK_MPI_SYS_Init());
  CHECK(!RK_MPI_MB_ConvertToAudBuffer(NULL));
  CHECK(RK_MPI_AENC_CreateChn(0, NULL) < 0);
  CHECK(RK_MPI_ADEC_CreateChn(0, NULL) < 0);
  CHECK(RK_MPI_AENC_GetFd(-1) < 0);
  CHECK(RK_MPI_AENC_DestroyChn(-1) < 0);
  CHECK(RK_MPI_ADEC_DestroyChn(-1) < 0);
  AENC_CHN_ATTR_S enc = {0};
  ADEC_CHN_ATTR_S dec = {0};
  enc.enCodecType = dec.enCodecType = RK_CODEC_TYPE_H264;
  CHECK(RK_MPI_AENC_CreateChn(0, &enc) < 0);
  CHECK(RK_MPI_ADEC_CreateChn(0, &dec) < 0);
  enc.enCodecType = dec.enCodecType = RK_CODEC_TYPE_G711A;
  CHECK(RK_MPI_AENC_CreateChn(0, &enc) < 0);
  CHECK(RK_MPI_ADEC_CreateChn(0, &dec) < 0);
  check_audio(RK_CODEC_TYPE_G711A);
  check_audio(RK_CODEC_TYPE_G711U);
}
