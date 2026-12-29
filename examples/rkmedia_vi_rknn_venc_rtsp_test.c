// Copyright 2020 Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <stdatomic.h>

#include "common/ssd_files.h"
#include "common/ssd_rga.h"

#include "librtsp/rtsp_demo.h"
#include "rkmedia_api.h"
#include "rkmedia_venc.h"
#include "rknn_api.h"

#ifdef RKAIQ
#include "common/sample_common.h"
#endif

#define MAX_SESSION_NUM 2
#define DRAW_INDEX 0
#define RK_NN_INDEX 1
// SSD
static char *g_box_priors = "/oem/usr/share/rknn_model/box_priors.txt";
static char *g_labels_list = "/oem/usr/share/rknn_model/coco_labels_list.txt";
static char *g_ssd_path =
    "/oem/usr/share/rknn_model/ssd_inception_v2_rv1109_rv1126.rknn";

#define OBJ_NUMB_MAX_SIZE 64

typedef struct _BOX_RECT {
  int left;
  int right;
  int top;
  int bottom;
} BOX_RECT;

typedef struct __detect_result_t {
  char name[OBJ_NAME_MAX_SIZE];
  BOX_RECT box;
  float prop;
} detect_result_t;

typedef struct _detect_result_group_t {
  int id;
  int count;
  detect_result_t results[OBJ_NUMB_MAX_SIZE];
} detect_result_group_t;

#define Y_SCALE 10.0f
#define X_SCALE 10.0f
#define H_SCALE 5.0f
#define W_SCALE 5.0f

float MIN_SCORE = 0.4f;
float NMS_THRESHOLD = 0.45f;

static char labels[NUM_CLASS][OBJ_NAME_MAX_SIZE];
static float box_priors[4][NUM_RESULTS];

float CalculateOverlap(float xmin0, float ymin0, float xmax0, float ymax0,
                       float xmin1, float ymin1, float xmax1, float ymax1) {
  float w = fmax(0.f, fmin(xmax0, xmax1) - fmax(xmin0, xmin1));
  float h = fmax(0.f, fmin(ymax0, ymax1) - fmax(ymin0, ymin1));
  float i = w * h;
  float u =
      (xmax0 - xmin0) * (ymax0 - ymin0) + (xmax1 - xmin1) * (ymax1 - ymin1) - i;
  return u <= 0.f ? 0.f : (i / u);
}

float unexpit(float y) { return -1.0 * logf((1.0 / y) - 1.0); }

float expit(float x) { return (float)(1.0 / (1.0 + expf(-x))); }

void decodeCenterSizeBoxes(float *predictions,
                           float (*boxPriors)[NUM_RESULTS]) {

  for (int i = 0; i < NUM_RESULTS; ++i) {
    float ycenter =
        predictions[i * 4 + 0] / Y_SCALE * boxPriors[2][i] + boxPriors[0][i];
    float xcenter =
        predictions[i * 4 + 1] / X_SCALE * boxPriors[3][i] + boxPriors[1][i];
    float h = (float)expf(predictions[i * 4 + 2] / H_SCALE) * boxPriors[2][i];
    float w = (float)expf(predictions[i * 4 + 3] / W_SCALE) * boxPriors[3][i];

    float ymin = ycenter - h / 2.0f;
    float xmin = xcenter - w / 2.0f;
    float ymax = ycenter + h / 2.0f;
    float xmax = xcenter + w / 2.0f;

    predictions[i * 4 + 0] = ymin;
    predictions[i * 4 + 1] = xmin;
    predictions[i * 4 + 2] = ymax;
    predictions[i * 4 + 3] = xmax;
  }
}

int filterValidResult(float *outputClasses, int (*output)[NUM_RESULTS],
                      int numClasses, float *props) {
  int validCount = 0;
  float min_score = unexpit(MIN_SCORE);

  // Scale them back to the input size.
  for (int i = 0; i < NUM_RESULTS; ++i) {
    float topClassScore = (float)(-1000.0);
    int topClassScoreIndex = -1;

    // Skip the first catch-all class.
    for (int j = 1; j < numClasses; ++j) {
      // x and expit(x) has same monotonicity
      // so compare x and comare expit(x) is same
      // float score = expit(outputClasses[i*numClasses+j]);
      float score = outputClasses[i * numClasses + j];

      if (score > topClassScore) {
        topClassScoreIndex = j;
        topClassScore = score;
      }
    }

    if (topClassScore >= min_score) {
      output[0][validCount] = i;
      output[1][validCount] = topClassScoreIndex;
      props[validCount] =
          expit(outputClasses[i * numClasses + topClassScoreIndex]);
      ++validCount;
    }
  }

  return validCount;
}

int nms(int validCount, float *outputLocations, int (*output)[NUM_RESULTS]) {
  for (int i = 0; i < validCount; ++i) {
    if (output[0][i] == -1) {
      continue;
    }
    int n = output[0][i];
    for (int j = i + 1; j < validCount; ++j) {
      int m = output[0][j];
      if (m == -1) {
        continue;
      }
      float xmin0 = outputLocations[n * 4 + 1];
      float ymin0 = outputLocations[n * 4 + 0];
      float xmax0 = outputLocations[n * 4 + 3];
      float ymax0 = outputLocations[n * 4 + 2];

      float xmin1 = outputLocations[m * 4 + 1];
      float ymin1 = outputLocations[m * 4 + 0];
      float xmax1 = outputLocations[m * 4 + 3];
      float ymax1 = outputLocations[m * 4 + 2];

      float iou = CalculateOverlap(xmin0, ymin0, xmax0, ymax0, xmin1, ymin1,
                                   xmax1, ymax1);

      if (iou >= NMS_THRESHOLD) {
        output[0][j] = -1;
      }
    }
  }
  return 0;
}

static void sort(int output[][NUM_RESULTS], float *props, int sz) {
  int i = 0;
  int j = 0;

  if (sz < 2) {
    return;
  }

  for (i = 0; i < sz - 1; i++) {

    int top = i;
    for (j = i + 1; j < sz; j++) {
      if (props[top] < props[j]) {
        top = j;
      }
    }

    if (i != top) {
      int tmp1 = output[0][i];
      int tmp2 = output[1][i];
      float prop = props[i];
      output[0][i] = output[0][top];
      output[1][i] = output[1][top];
      props[i] = props[top];
      output[0][top] = tmp1;
      output[1][top] = tmp2;
      props[top] = prop;
    }
  }
}

int postProcessSSD(float *predictions, float *output_classes, int width,
                   int height, detect_result_group_t *group) {
  int output[2][NUM_RESULTS] = {0};
  float props[NUM_RESULTS] = {0};
  group->count = 0;
  decodeCenterSizeBoxes(predictions, box_priors);

  int validCount = filterValidResult(output_classes, output, NUM_CLASS, props);

  sort(output, props, validCount);

  /* detect nest box */
  nms(validCount, predictions, output);

  int last_count = 0;
  for (int i = 0; i < validCount && last_count < OBJ_NUMB_MAX_SIZE; ++i) {
    if (output[0][i] == -1) {
      continue;
    }
    int n = output[0][i];
    int topClassScoreIndex = output[1][i];

    float *box = predictions + 4 * n;
    if (!isfinite(box[0]) || !isfinite(box[1]) || !isfinite(box[2]) ||
        !isfinite(box[3]))
      continue;
    int x1 = (int)(fmaxf(0, fminf(1, box[1])) * width);
    int y1 = (int)(fmaxf(0, fminf(1, box[0])) * height);
    int x2 = (int)(fmaxf(0, fminf(1, box[3])) * width);
    int y2 = (int)(fmaxf(0, fminf(1, box[2])) * height);
    if (x1 >= x2 || y1 >= y2)
      continue;
    char *label = labels[topClassScoreIndex];

    group->results[last_count].box.left = x1;
    group->results[last_count].box.top = y1;
    group->results[last_count].box.right = x2;
    group->results[last_count].box.bottom = y2;
    group->results[last_count].prop = props[i];
    memcpy(group->results[last_count].name, label, OBJ_NAME_MAX_SIZE);

    last_count++;
  }

  group->count = last_count;
  return 0;
}

// Only the latest result belongs on a live frame. Copy it under the mutex
// and draw outside the lock. An empty result supersedes earlier detections.
static detect_result_group_t latest;
static pthread_mutex_t result_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool running = true;
static volatile sig_atomic_t interrupted;
static int use_bgr = 1;

static rtsp_demo_handle g_rtsplive = NULL;

struct Session {
  char path[64];
  CODEC_TYPE_E video_type;
  RK_U32 u32Width;
  RK_U32 u32Height;
  IMAGE_TYPE_E enImageType;
  char videopath[120];

  rtsp_session_handle session;
  MPP_CHN_S stViChn;
  MPP_CHN_S stVenChn;
};

struct demo_cfg {
  int session_count;
  struct Session session_cfg[MAX_SESSION_NUM];
};

struct demo_cfg cfg;

static void sig_proc(int signo) {
  (void)signo;
  interrupted = 1;
}

// VI may return padded NV12. Read the actual strides before touching a frame.
static int frame_info(MEDIA_BUFFER mb, MB_IMAGE_INFO_S *info) {
  if (RK_MPI_MB_GetImageInfo(mb, info) || info->enImgType != IMAGE_TYPE_NV12 ||
      !info->u32Width || !info->u32Height ||
      info->u32HorStride < info->u32Width ||
      info->u32VerStride < info->u32Height || info->u32HorStride > INT_MAX ||
      info->u32VerStride > INT_MAX ||
      ((info->u32Width | info->u32Height | info->u32HorStride |
        info->u32VerStride) &
       1))
    return -1;
  uint64_t bytes = (uint64_t)info->u32HorStride * info->u32VerStride * 3 / 2;
  return bytes <= RK_MPI_MB_GetSize(mb) ? 0 : -1;
}

static void nv12_border(unsigned char *pic, int pic_w, int pic_h, int rect_x,
                        int rect_y, int rect_w, int rect_h, int R, int G,
                        int B) {
  /* Set up the rectangle border size */
  const int border = 5;

  /* RGB convert YUV */
  int Y, U, V;
  Y = 0.299 * R + 0.587 * G + 0.114 * B;
  U = -0.1687 * R - 0.3313 * G + 0.5 * B + 128;
  V = 0.5 * R - 0.4187 * G - 0.0813 * B + 128;
  /* Locking the scope of rectangle border range */
  int j, k;
  for (j = rect_y; j < rect_y + rect_h; j++) {
    for (k = rect_x; k < rect_x + rect_w; k++) {
      if (k < (rect_x + border) || k > (rect_x + rect_w - border) ||
          j < (rect_y + border) || j > (rect_y + rect_h - border)) {
        /* Components of YUV's storage address index */
        size_t y_index = (size_t)j * pic_w + k;
        size_t u_index = ((size_t)pic_h + j / 2) * pic_w + (k & ~1);
        size_t v_index = u_index + 1;
        /* set up YUV's conponents value of rectangle border */
        pic[y_index] = Y;
        pic[u_index] = U;
        pic[v_index] = V;
      }
    }
  }
}

static void printRKNNTensor(rknn_tensor_attr *attr) {
  printf("index=%d name=%s n_dims=%d dims=[%d %d %d %d] n_elems=%d size=%d "
         "fmt=%d type=%d qnt_type=%d fl=%d zp=%d scale=%f\n",
         attr->index, attr->name, attr->n_dims, attr->dims[3], attr->dims[2],
         attr->dims[1], attr->dims[0], attr->n_elems, attr->size, attr->fmt,
         attr->type, attr->qnt_type, attr->fl, attr->zp, attr->scale);
}

static int check_model(rknn_context ctx) {
  rknn_input_output_num io = {0};
  if (rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) != RKNN_SUCC ||
      io.n_input != 1 || io.n_output != 2)
    return -1;
  rknn_tensor_attr input = {0};
  if (rknn_query(ctx, RKNN_QUERY_INPUT_ATTR, &input, sizeof(input)) !=
          RKNN_SUCC ||
      input.n_elems != MODEL_INPUT_BYTES)
    return -1;
  printRKNNTensor(&input);
  const unsigned expected[] = {4 * NUM_RESULTS, NUM_CLASS * NUM_RESULTS};
  for (unsigned i = 0; i < 2; ++i) {
    rknn_tensor_attr output = {0};
    output.index = i;
    if (rknn_query(ctx, RKNN_QUERY_OUTPUT_ATTR, &output, sizeof(output)) !=
            RKNN_SUCC ||
        output.n_elems != expected[i])
      return -1;
    printRKNNTensor(&output);
  }
  return 0;
}

static int detect(rknn_context ctx, unsigned char *pixels) {
  rknn_input input = {0};
  input.type = RKNN_TENSOR_UINT8;
  input.size = MODEL_INPUT_BYTES;
  input.fmt = RKNN_TENSOR_NHWC;
  input.buf = pixels;
  if (rknn_inputs_set(ctx, 1, &input) != RKNN_SUCC ||
      rknn_run(ctx, NULL) != RKNN_SUCC)
    return -1;

  rknn_output outputs[2] = {0};
  outputs[1].index = 1;
  outputs[0].want_float = outputs[1].want_float = 1;
  if (rknn_outputs_get(ctx, 2, outputs, NULL) != RKNN_SUCC)
    return -1;
  detect_result_group_t result = {0};
  int ret = -1;
  if (outputs[0].buf && outputs[1].buf &&
      outputs[0].size >= NUM_RESULTS * 4 * sizeof(float) &&
      outputs[1].size >= NUM_RESULTS * NUM_CLASS * sizeof(float))
    ret = postProcessSSD(outputs[0].buf, outputs[1].buf, MODEL_INPUT_SIZE,
                         MODEL_INPUT_SIZE, &result);
  if (rknn_outputs_release(ctx, 2, outputs) != RKNN_SUCC || ret)
    return -1;

  pthread_mutex_lock(&result_lock);
  latest = result;
  pthread_mutex_unlock(&result_lock);
  return 0;
}

static void *GetMediaBuffer(void *arg) {
  rknn_context ctx = *(rknn_context *)arg;
  unsigned char *pixels = malloc(MODEL_BUFFER_BYTES);
  if (!pixels) {
    running = false;
    return NULL;
  }
  while (running) {
    MEDIA_BUFFER buffer = RK_MPI_SYS_GetMediaBuffer(RK_ID_VI, RK_NN_INDEX, 100);
    if (!buffer)
      continue;
    MB_IMAGE_INFO_S info;
    int ret = frame_info(buffer, &info);
    if (!ret)
      ret = ssd_preprocess(RK_MPI_MB_GetFD(buffer), RK_MPI_MB_GetPtr(buffer),
                           info.u32Width, info.u32Height, info.u32HorStride,
                           info.u32VerStride, pixels, use_bgr);
    RK_MPI_MB_ReleaseBuffer(buffer);
    if (ret || detect(ctx, pixels)) {
      fprintf(stderr, "SSD preprocessing or inference failed\n");
      running = false;
      break;
    }
  }
  free(pixels);
  return NULL;
}

static int draw_results(MEDIA_BUFFER buffer,
                        const detect_result_group_t *group) {
  MB_IMAGE_INFO_S info;
  unsigned char *ptr = RK_MPI_MB_GetPtr(buffer);
  if (!ptr || frame_info(buffer, &info) ||
      RK_MPI_MB_BeginCPUAccess(buffer, RK_FALSE))
    return -1;

  for (int i = 0; i < group->count; ++i) {
    const detect_result_t *object = &group->results[i];
    if (strcmp(object->name, "person") || object->prop < 0.5f)
      continue;
    const BOX_RECT *box = &object->box;
    int left = (int64_t)box->left * info.u32Width / MODEL_INPUT_SIZE;
    int top = (int64_t)box->top * info.u32Height / MODEL_INPUT_SIZE;
    int right = (int64_t)box->right * info.u32Width / MODEL_INPUT_SIZE;
    int bottom = (int64_t)box->bottom * info.u32Height / MODEL_INPUT_SIZE;
    nv12_border(ptr, info.u32HorStride, info.u32VerStride, left, top,
                right - left, bottom - top, 0, 0, 255);
  }
  return RK_MPI_MB_EndCPUAccess(buffer, RK_FALSE);
}

static void *MainStream(void *arg) {
  (void)arg;
  while (running) {
    MEDIA_BUFFER buffer = RK_MPI_SYS_GetMediaBuffer(RK_ID_VI, DRAW_INDEX, 100);
    if (!buffer)
      continue;
    detect_result_group_t result;
    pthread_mutex_lock(&result_lock);
    result = latest;
    latest.count = 0;
    pthread_mutex_unlock(&result_lock);

    if ((result.count && draw_results(buffer, &result)) ||
        RK_MPI_SYS_SendMediaBuffer(RK_ID_VENC, DRAW_INDEX, buffer))
      running = false;
    RK_MPI_MB_ReleaseBuffer(buffer);
  }
  return NULL;
}

static void dump_cfg() {
  for (int i = 0; i < cfg.session_count; i++) {
    printf("rtsp path = %s.\n", cfg.session_cfg[i].path);
    printf("video_type = %d.\n", cfg.session_cfg[i].video_type);
    printf("width = %d.\n", cfg.session_cfg[i].u32Width);
    printf("height = %d.\n", cfg.session_cfg[i].u32Height);
    printf("video path =%s.\n", cfg.session_cfg[i].videopath);
    printf("image type = %u.\n", cfg.session_cfg[i].enImageType);
  }
}

static int load_cfg(const char *cfg_file) {
  // cfgline:
  // path=%s video_type=%d width=%u height=%u
  FILE *fp = fopen(cfg_file, "r");
  char line[1024];
  int count = 0;

  if (!fp) {
    fprintf(stderr, "open %s failed\n", cfg_file);
    return -1;
  }

  memset(&cfg, 0, sizeof(cfg));
  while (fgets(line, sizeof(line), fp)) {
    const char *p = line + strspn(line, " \t\r\n");
    if (!*p || *p == '#')
      continue;
    if (count >= MAX_SESSION_NUM)
      goto invalid;
    struct Session *session = &cfg.session_cfg[count];
    unsigned codec, type;
    if (sscanf(p, "path=%63s", session->path) != 1 ||
        !(p = strstr(p, "video_type=")) ||
        sscanf(
            p,
            "video_type=%u width=%u height=%u image_type=%u video_path=%119s",
            &codec, &session->u32Width, &session->u32Height, &type,
            session->videopath) != 5 ||
        (codec != RK_CODEC_TYPE_H264 && codec != RK_CODEC_TYPE_H265) ||
        type != IMAGE_TYPE_NV12 || !session->u32Width || !session->u32Height ||
        ((session->u32Width | session->u32Height) & 1) ||
        (uint64_t)session->u32Width * session->u32Height > UINT_MAX / 30)
      goto invalid;
    session->video_type = codec;
    session->enImageType = type;
    ++count;
  }
  if (ferror(fp) || count != MAX_SESSION_NUM)
    goto invalid;
  cfg.session_count = count;
  fclose(fp);
  dump_cfg();
  return 0;

invalid:
  fprintf(stderr, "%s requires two NV12 sessions with H.264 or H.265\n",
          cfg_file);
  fclose(fp);
  return -1;
}

static int SAMPLE_COMMON_VI_Start(struct Session *session,
                                  VI_CHN_WORK_MODE mode, RK_S32 vi_pipe) {
  VI_CHN_ATTR_S vi_chn_attr = {0};

  vi_chn_attr.u32BufCnt = 3;
  vi_chn_attr.u32Width = session->u32Width;
  vi_chn_attr.u32Height = session->u32Height;
  vi_chn_attr.enWorkMode = mode;
  vi_chn_attr.pcVideoNode = session->videopath;
  vi_chn_attr.enPixFmt = session->enImageType;

  if (RK_MPI_VI_SetChnAttr(vi_pipe, session->stViChn.s32ChnId, &vi_chn_attr))
    return -1;
  return RK_MPI_VI_EnableChn(vi_pipe, session->stViChn.s32ChnId);
}

static int SAMPLE_COMMON_VENC_Start(struct Session *session) {
  VENC_CHN_ATTR_S venc_chn_attr;
  memset(&venc_chn_attr, 0, sizeof(venc_chn_attr));

  venc_chn_attr.stVencAttr.enType = session->video_type;

  venc_chn_attr.stVencAttr.imageType = session->enImageType;

  venc_chn_attr.stVencAttr.u32PicWidth = session->u32Width;
  venc_chn_attr.stVencAttr.u32PicHeight = session->u32Height;
  venc_chn_attr.stVencAttr.u32VirWidth = session->u32Width;
  venc_chn_attr.stVencAttr.u32VirHeight = session->u32Height;
  venc_chn_attr.stVencAttr.u32Profile = 77;

  switch (venc_chn_attr.stVencAttr.enType) {
  case RK_CODEC_TYPE_H264:
    venc_chn_attr.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
    venc_chn_attr.stRcAttr.stH264Cbr.u32Gop = 30;
    venc_chn_attr.stRcAttr.stH264Cbr.u32BitRate =
        session->u32Width * session->u32Height * 30 / 14;
    venc_chn_attr.stRcAttr.stH264Cbr.fr32DstFrameRateDen = 1;
    venc_chn_attr.stRcAttr.stH264Cbr.fr32DstFrameRateNum = 30;
    venc_chn_attr.stRcAttr.stH264Cbr.u32SrcFrameRateDen = 1;
    venc_chn_attr.stRcAttr.stH264Cbr.u32SrcFrameRateNum = 30;
    break;
  case RK_CODEC_TYPE_H265:
    venc_chn_attr.stRcAttr.enRcMode = VENC_RC_MODE_H265VBR;
    venc_chn_attr.stRcAttr.stH265Vbr.u32Gop = 30;
    venc_chn_attr.stRcAttr.stH265Vbr.u32MaxBitRate =
        session->u32Width * session->u32Height * 30 / 14;
    venc_chn_attr.stRcAttr.stH265Vbr.fr32DstFrameRateDen = 1;
    venc_chn_attr.stRcAttr.stH265Vbr.fr32DstFrameRateNum = 30;
    venc_chn_attr.stRcAttr.stH265Vbr.u32SrcFrameRateDen = 1;
    venc_chn_attr.stRcAttr.stH265Vbr.u32SrcFrameRateNum = 30;
    break;
  default:
    printf("error: video codec not support.\n");
    break;
  }

  return RK_MPI_VENC_CreateChn(session->stVenChn.s32ChnId, &venc_chn_attr);
}

static RK_CHAR optstr[] = "?::a::c:b:l:p:I:M:";
static const struct option long_options[] = {
    {"aiq", optional_argument, NULL, 'a'},
    {"cfg_path", required_argument, NULL, 'c'},
    {"box_priors", required_argument, NULL, 'b'},
    {"labels_list", required_argument, NULL, 'l'},
    {"ssd_path", required_argument, NULL, 'p'},
    {"camid", required_argument, NULL, 'I'},
    {"multictx", required_argument, NULL, 'M'},
    {"rgb", no_argument, NULL, 'R'},
    {"help", optional_argument, NULL, '?'},
    {NULL, 0, NULL, 0},
};

static void print_usage(const RK_CHAR *name) {
  printf("usage example:\n");
#ifdef RKAIQ
  printf("\t%s [-a [iqfiles_dir]] "
         "[-I 0] "
         "[-M 0] "
         "[-b box_priors.txt] "
         "[-l coco_labels_list.txt] "
         "[-p ssd_inception_v2_rv1109_rv1126.rknn] "
         "[-c rtsp-nn.cfg]\n",
         name);
  printf("\t-a | --aiq: enable aiq with dirpath provided, eg:-a "
         "/oem/etc/iqfiles/, "
         "set dirpath empty to using path by default, without this option aiq "
         "should run in other application\n");
  printf("\t-M | --multictx: switch of multictx in isp, set 0 to disable, set "
         "1 to enable. Default: 0\n");
#else
  printf("\t%s "
         "[-I 0] "
         "[-b box_priors.txt] "
         "[-l coco_labels_list.txt] "
         "[-p ssd_inception_v2_rv1109_rv1126.rknn] "
         "[-c rtsp-nn.cfg]\n",
         name);
#endif
  printf("\t--rgb: use RGB input instead of the legacy BGR order.\n");
  printf("\t-I | --camid: camera ctx id, Default 0\n");
  printf("\t-b | --box_priors: box_priors path, Default: "
         "\"/oem/usr/share/rknn_model/box_priors.txt\"\n");
  printf("\t-l | --labels_list: labels_list path, Default: "
         "\"/oem/usr/share/rknn_model/coco_labels_list.txt\"\n");
  printf("\t-p | --ssd_path: ssd mode path, Default: "
         "\"/oem/usr/share/rknn_model/ssd_inception_v2_rv1109_rv1126.rknn\"\n");
  printf("\t-c | --cfg_path: rtsp cfg path, Default: "
         "\"/oem/usr/share/rtsp-nn.cfg\"\n");
  printf("\trstp: rtsp://<ip>/live/main_stream\n");
}

int main(int argc, char **argv) {
  RK_CHAR *pCfgPath = "/oem/usr/share/rtsp-nn.cfg";
  RK_CHAR *pIqfilesPath = NULL;
  RK_S32 s32CamId = 0;
#ifdef RKAIQ
  RK_BOOL bMultictx = RK_FALSE;
#endif
  int c;
  while ((c = getopt_long(argc, argv, optstr, long_options, NULL)) != -1) {
    const char *tmp_optarg = optarg;
    switch (c) {
    case 'a':
      if (!optarg && NULL != argv[optind] && '-' != argv[optind][0]) {
        tmp_optarg = argv[optind++];
      }
      if (tmp_optarg) {
        pIqfilesPath = (char *)tmp_optarg;
      } else {
        pIqfilesPath = "/oem/etc/iqfiles/";
      }
      break;
    case 'R':
      use_bgr = 0;
      break;
    case 'c':
      pCfgPath = optarg;
      break;
    case 'b':
      g_box_priors = optarg;
      break;
    case 'l':
      g_labels_list = optarg;
      break;
    case 'p':
      g_ssd_path = optarg;
      break;
    case 'I':
      s32CamId = atoi(optarg);
      break;
#ifdef RKAIQ
    case 'M':
      if (atoi(optarg)) {
        bMultictx = RK_TRUE;
      }
      break;
#endif
    case '?':
    default:
      print_usage(argv[0]);
      return 0;
    }
  }

  printf("cfg path is %s\n", pCfgPath);
  printf("BOX_PRIORS_TXT_PATH is %s\n", g_box_priors);
  printf("LABEL_NALE_TXT_PATH is %s\n", g_labels_list);
  printf("MODEL_PATH is %s\n", g_ssd_path);
  printf("#CameraIdx: %d\n\n", s32CamId);
  if (load_cfg(pCfgPath) || loadLabelName(g_labels_list, labels) ||
      loadBoxPriors(g_box_priors, box_priors)) {
    fprintf(stderr, "Cannot read the session or SSD configuration\n");
    return EXIT_FAILURE;
  }

  int model_size;
  unsigned char *model = load_model(g_ssd_path, &model_size);
  if (!model) {
    fprintf(stderr, "Cannot load %s\n", g_ssd_path);
    return EXIT_FAILURE;
  }
  rknn_context ctx = 0;
#ifdef RKMEDIA_RKNN_TOOLKIT2
  int ret = rknn_init(&ctx, model, model_size, 0, NULL);
#else
  int ret = rknn_init(&ctx, model, model_size, 0);
#endif
  if (ret != RKNN_SUCC) {
    fprintf(stderr, "rknn_init failed: %d\n", ret);
    free(model);
    return EXIT_FAILURE;
  }

  int result = EXIT_FAILURE;
  int vi_count = 0, venc_count = 0;
  bool bound = false;
  pthread_t read_thread, main_stream_thread;
  bool reader_started = false, draw_started = false;
#ifdef RKAIQ
  bool isp_started = false;
#endif
  if (check_model(ctx)) {
    fprintf(stderr, "Model tensors do not match SSD Inception v2\n");
    goto cleanup;
  }
  signal(SIGINT, sig_proc);
  signal(SIGTERM, sig_proc);

  if (pIqfilesPath) {
#ifdef RKAIQ
    if (SAMPLE_COMM_ISP_Init(s32CamId, RK_AIQ_WORKING_MODE_NORMAL, bMultictx,
                             pIqfilesPath))
      goto cleanup;
    isp_started = true;
    if (SAMPLE_COMM_ISP_Run(s32CamId) ||
        SAMPLE_COMM_ISP_SetFrameRate(s32CamId, 30))
      goto cleanup;
#else
    fprintf(stderr, "ISP setup requires RKAIQ\n");
    goto cleanup;
#endif
  }

  g_rtsplive = rtsp_new_demo(554);
  if (!g_rtsplive || RK_MPI_SYS_Init())
    goto cleanup;

  for (int i = 0; i < cfg.session_count; ++i) {
    struct Session *session = &cfg.session_cfg[i];
    session->session = rtsp_new_session(g_rtsplive, session->path);
    int codec = session->video_type == RK_CODEC_TYPE_H264
                    ? RTSP_CODEC_ID_VIDEO_H264
                    : RTSP_CODEC_ID_VIDEO_H265;
    if (!session->session ||
        rtsp_set_video(session->session, codec, NULL, 0) < 0 ||
        rtsp_sync_video_ts(session->session, rtsp_get_reltime(),
                           rtsp_get_ntptime()) < 0)
      goto cleanup;

    session->stViChn.enModId = RK_ID_VI;
    session->stViChn.s32ChnId = i;
    if (SAMPLE_COMMON_VI_Start(session, VI_WORK_MODE_NORMAL, s32CamId))
      goto cleanup;
    ++vi_count;
    session->stVenChn.enModId = RK_ID_VENC;
    session->stVenChn.s32ChnId = i;
    if (SAMPLE_COMMON_VENC_Start(session))
      goto cleanup;
    ++venc_count;
    if (i == DRAW_INDEX) {
      if (RK_MPI_VI_StartStream(s32CamId, i))
        goto cleanup;
    } else {
      if (RK_MPI_SYS_Bind(&session->stViChn, &session->stVenChn))
        goto cleanup;
      bound = true;
    }
  }

  if (pthread_create(&read_thread, NULL, GetMediaBuffer, &ctx))
    goto cleanup;
  reader_started = true;
  if (pthread_create(&main_stream_thread, NULL, MainStream, NULL))
    goto cleanup;
  draw_started = true;

  while (running && !interrupted) {
    bool idle = true;
    for (int i = 0; i < cfg.session_count; ++i) {
      MEDIA_BUFFER buffer = RK_MPI_SYS_GetMediaBuffer(RK_ID_VENC, i, 0);
      if (!buffer)
        continue;
      idle = false;
      size_t size = RK_MPI_MB_GetSize(buffer);
      if (size > INT_MAX ||
          rtsp_tx_video(cfg.session_cfg[i].session, RK_MPI_MB_GetPtr(buffer),
                        (int)size, RK_MPI_MB_GetTimestamp(buffer)) < 0)
        running = false;
      RK_MPI_MB_ReleaseBuffer(buffer);
    }
    if (rtsp_do_event(g_rtsplive) < 0)
      break;
    if (idle)
      usleep(1000);
  }
  if (interrupted && running)
    result = EXIT_SUCCESS;

cleanup:
  running = false;
  if (reader_started)
    pthread_join(read_thread, NULL);
  if (draw_started)
    pthread_join(main_stream_thread, NULL);
  if (bound)
    RK_MPI_SYS_UnBind(&cfg.session_cfg[RK_NN_INDEX].stViChn,
                      &cfg.session_cfg[RK_NN_INDEX].stVenChn);
  while (venc_count)
    RK_MPI_VENC_DestroyChn(--venc_count);
  while (vi_count)
    RK_MPI_VI_DisableChn(s32CamId, --vi_count);
  if (g_rtsplive)
    rtsp_del_demo(g_rtsplive);
#ifdef RKAIQ
  if (isp_started)
    SAMPLE_COMM_ISP_Stop(s32CamId);
#endif
  rknn_destroy(ctx);
  free(model);
  return result;
}
