// Copyright 2020 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "common/sample_common.h"
#include "rkmedia_api.h"
#include "rkmedia_vdec.h"

#define INBUF_SIZE 4096

static volatile sig_atomic_t interrupted;
static atomic_bool quit;
static RK_U32 display_width = 720;
static RK_U32 display_height = 1280;
static void sigterm_handler(int sig) {
  (void)sig;
  interrupted = 1;
}

static void *GetMediaBuffer(void *arg) {
  int *result = arg;
  *result = EXIT_FAILURE;
  MEDIA_BUFFER mb = NULL;
  int ret = 0;

  MPP_CHN_S VdecChn, VoChn;
  VdecChn.enModId = RK_ID_VDEC;
  VdecChn.s32DevId = 0;
  VdecChn.s32ChnId = 0;
  VoChn.enModId = RK_ID_VO;
  VoChn.s32DevId = 0;
  VoChn.s32ChnId = 0;

  mb = RK_MPI_SYS_GetMediaBuffer(RK_ID_VDEC, 0, 5000);
  if (!mb) {
    quit = true;
    printf("RK_MPI_SYS_GetMediaBuffer get null buffer in 5s...\n");
    return NULL;
  }

  MB_IMAGE_INFO_S stImageInfo = {0};
  ret = RK_MPI_MB_GetImageInfo(mb, &stImageInfo);
  if (ret) {
    printf("Get image info failed! ret = %d\n", ret);
    RK_MPI_MB_ReleaseBuffer(mb);
    quit = true;
    return NULL;
  }

  printf("Get Frame:ptr:%p, fd:%d, size:%zu, mode:%d, channel:%d, "
         "timestamp:%lld, ImgInfo:<wxh %dx%d, fmt 0x%x>\n",
         RK_MPI_MB_GetPtr(mb), RK_MPI_MB_GetFD(mb), RK_MPI_MB_GetSize(mb),
         RK_MPI_MB_GetModeID(mb), RK_MPI_MB_GetChannelID(mb),
         RK_MPI_MB_GetTimestamp(mb), stImageInfo.u32Width,
         stImageInfo.u32Height, stImageInfo.enImgType);

  VO_CHN_ATTR_S stVoAttr = {0};
  stVoAttr.pcDevNode = "/dev/dri/card0";
  stVoAttr.emPlaneType = VO_PLANE_OVERLAY;
  stVoAttr.enImgType = stImageInfo.enImgType;
  stVoAttr.u16Zpos = 1;
  stVoAttr.u32Width = display_width;
  stVoAttr.u32Height = display_height;
  stVoAttr.stImgRect.s32X = 0;
  stVoAttr.stImgRect.s32Y = 0;
  stVoAttr.stImgRect.u32Width = stImageInfo.u32Width;
  stVoAttr.stImgRect.u32Height = stImageInfo.u32Height;
  stVoAttr.stDispRect.s32X = 0;
  stVoAttr.stDispRect.s32Y = 0;
  stVoAttr.stDispRect.u32Width = display_width;
  stVoAttr.stDispRect.u32Height = display_height;
  ret = RK_MPI_VO_CreateChn(0, &stVoAttr);
  if (ret) {
    RK_MPI_MB_ReleaseBuffer(mb);
    printf("Create VO[0] failed! ret=%d\n", ret);
    quit = true;
    return NULL;
  }

  // The format probe consumed the first frame. This may be the only frame
  // in the file, so display it before binding the remaining stream.
  ret = RK_MPI_SYS_SendMediaBuffer(RK_ID_VO, 0, mb);
  RK_MPI_MB_ReleaseBuffer(mb);
  if (ret) {
    RK_MPI_VO_DestroyChn(0);
    quit = true;
    return NULL;
  }
  ret = RK_MPI_SYS_Bind(&VdecChn, &VoChn);
  if (ret) {
    printf("Bind VDEC[0] to VO[0] failed! ret=%d\n", ret);
    RK_MPI_VO_DestroyChn(0);
    quit = true;
    return NULL;
  }

  while (!quit && !interrupted) {
    usleep(50000);
  }

  ret = RK_MPI_SYS_UnBind(&VdecChn, &VoChn);
  if (ret)
    printf("UnBind VDECp[0] to VO[0] failed! ret=%d\n", ret);

  *result = ret ? EXIT_FAILURE : EXIT_SUCCESS;
  ret = RK_MPI_VO_DestroyChn(VoChn.s32ChnId);
  if (ret) {
    *result = EXIT_FAILURE;
    printf("Destroy VO[0] failed! ret=%d\n", ret);
  }

  return NULL;
}

static RK_CHAR optstr[] = "?::i:o:f:w:h:t:l:";
static void print_usage() {
  printf("usage example: rkmedia_vdec_test -w 720 -h 480 -i /userdata/out.jpeg "
         "-f 0 -t JPEG.\n");
  printf("\t-w: DisplayWidth, Default: 720\n");
  printf("\t-h: DisplayHeight, Default: 1280\n");
  printf("\t-i: InputFilePath, Default: NULL\n");
  printf("\t-f: 1:hardware; 0:software. Default:hardware\n");
  printf("\t-l: LoopSwitch; 0:NoLoop; 1:Loop. Default: 0.\n");
  printf("\t-t: codec type, Default H264, support H264/H265/JPEG.\n");
}

static RK_U32 parse_dimension(const char *text) {
  char *end;
  errno = 0;
  long value = strtol(text, &end, 10);
  return errno || *end || value <= 0 || value > INT_MAX ? 0 : (RK_U32)value;
}

int main(int argc, char *argv[]) {
  RK_CHAR *pcFileName = NULL;
  RK_BOOL bIsHardware = RK_TRUE;
  RK_U32 u32Loop = 0;
  CODEC_TYPE_E enCodecType = RK_CODEC_TYPE_H264;
  int c, ret;

  while ((c = getopt(argc, argv, optstr)) != -1) {
    switch (c) {
    case 'w':
      display_width = parse_dimension(optarg);
      break;
    case 'h':
      display_height = parse_dimension(optarg);
      break;
    case 'i':
      pcFileName = optarg;
      break;
    case 'f':
      bIsHardware = atoi(optarg) ? RK_TRUE : RK_FALSE;
      break;
    case 'l':
      u32Loop = atoi(optarg);
      break;
    case 't':
      if (strcmp(optarg, "H264") == 0) {
        enCodecType = RK_CODEC_TYPE_H264;
      } else if (strcmp(optarg, "H265") == 0) {
        enCodecType = RK_CODEC_TYPE_H265;
      } else if (strcmp(optarg, "JPEG") == 0) {
        enCodecType = RK_CODEC_TYPE_JPEG;
      } else {
        print_usage();
        return EXIT_FAILURE;
      }
      break;
    case '?':
    default:
      print_usage();
      return 0;
    }
  }

  if (!pcFileName || !display_width || !display_height) {
    print_usage();
    return EXIT_FAILURE;
  }
  printf("#FileName: %s\n", pcFileName);
  printf("#Display wxh: %ux%u\n", display_width, display_height);
  printf("#Decode Mode: %s\n", bIsHardware ? "Hardware" : "Software");
  printf("#Loop Cnt: %d\n", u32Loop);

  signal(SIGINT, sigterm_handler);

  FILE *infile = fopen(pcFileName, "rb");
  if (!infile) {
    perror(pcFileName);
    return EXIT_FAILURE;
  }

  if (RK_MPI_SYS_Init()) {
    fclose(infile);
    return EXIT_FAILURE;
  }

  // VDEC
  VDEC_CHN_ATTR_S stVdecAttr = {0};
  stVdecAttr.enCodecType = enCodecType;
  stVdecAttr.enMode = VIDEO_MODE_FRAME;
  if (bIsHardware) {
    if (stVdecAttr.enCodecType == RK_CODEC_TYPE_JPEG) {
      stVdecAttr.enMode = VIDEO_MODE_FRAME;
    } else {
      stVdecAttr.enMode = VIDEO_MODE_STREAM;
    }
    stVdecAttr.enDecodecMode = VIDEO_DECODEC_HADRWARE;
  } else {
    stVdecAttr.enMode = VIDEO_MODE_FRAME;
    stVdecAttr.enDecodecMode = VIDEO_DECODEC_SOFTWARE;
  }

  RK_U32 data_size = INBUF_SIZE;
  if (stVdecAttr.enMode == VIDEO_MODE_FRAME) {
    if (fseek(infile, 0, SEEK_END) != 0) {
      fclose(infile);
      return EXIT_FAILURE;
    }
    long length = ftell(infile);
    if (length <= 0 || (unsigned long)length > UINT32_MAX ||
        fseek(infile, 0, SEEK_SET) != 0) {
      fclose(infile);
      return EXIT_FAILURE;
    }
    data_size = (RK_U32)length;
  }

  ret = RK_MPI_VDEC_CreateChn(0, &stVdecAttr);
  if (ret) {
    fprintf(stderr, "Create VDEC[0] failed! ret=%d\n", ret);
    fclose(infile);
    return EXIT_FAILURE;
  }

  pthread_t read_thread;
  int display_result = EXIT_FAILURE;
  if (pthread_create(&read_thread, NULL, GetMediaBuffer, &display_result)) {
    RK_MPI_VDEC_DestroyChn(0);
    fclose(infile);
    return EXIT_FAILURE;
  }

  while (!quit && !interrupted) {
    MEDIA_BUFFER mb = RK_MPI_MB_CreateBuffer(data_size, RK_FALSE, 0);
    if (!mb) {
      ret = EXIT_FAILURE;
      break;
    }
    size_t read_size = fread(RK_MPI_MB_GetPtr(mb), 1, data_size, infile);
    // A short final read may set EOF while still returning valid data.
    if (!read_size || ferror(infile)) {
      RK_MPI_MB_ReleaseBuffer(mb);
      if (ferror(infile)) {
        ret = EXIT_FAILURE;
      } else if (u32Loop && ftell(infile) > 0) {
        if (!fseek(infile, 0, SEEK_SET))
          continue;
        ret = EXIT_FAILURE;
      }
      break;
    }
    ret = RK_MPI_MB_SetSize(mb, read_size);
    if (!ret)
      ret = RK_MPI_SYS_SendMediaBuffer(RK_ID_VDEC, 0, mb);
    RK_MPI_MB_ReleaseBuffer(mb);
    if (ret)
      break;
    usleep(30 * 1000);
  }

  quit = true;
  pthread_join(read_thread, NULL);
  int destroy_result = RK_MPI_VDEC_DestroyChn(0);
  fclose(infile);
  return ret || destroy_result || display_result ? EXIT_FAILURE : EXIT_SUCCESS;
}
