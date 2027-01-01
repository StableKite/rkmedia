// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <cerrno>
#include <sstream>
#include <string>
#include <unistd.h>

#include "encoder.h"
#include "image.h"
#include "key_string.h"
#include "media_config.h"
#include "media_type.h"
#include "message.h"
#include "stream.h"
#include "utils.h"

#include "osd/color_table.h"
#include "../flow/mixer_luma.h"
#include "rkmedia_adec.h"
#include "rkmedia_api.h"
#include "rkmedia_buffer.h"
#include "rkmedia_buffer_impl.h"
#include "rkmedia_utils.h"
#ifdef RKMEDIA_RKRGA_ENABLED
#include "rga_c_api.h"
#endif

using namespace easymedia;

#define VI_DEBUG_PATH "/sys/module/video_rkispp/parameters/sendreg_withstream"

typedef enum rkCHN_OUT_CB_STATUS {
  CHN_OUT_CB_INIT, // out_cb enable by chn init
  CHN_OUT_CB_USER, // out_cb enable by user set
  CHN_OUT_CB_LUMA, // out_cb enable by luma api
  CHN_OUT_CB_CLOSE // out_cb disable
} CHN_OUT_CB_STATUS;

typedef enum rkCHN_STATUS {
  CHN_STATUS_STOPPING = -1,
  CHN_STATUS_CLOSED = 0,
  CHN_STATUS_READY, // params is confirmed.
  CHN_STATUS_OPEN,
  CHN_STATUS_BIND,
  // ToDo...
} CHN_STATUS;

typedef struct _RkmediaVencAttr {
  VENC_CHN_ATTR_S attr;
  VENC_CHN_PARAM_S param;
  VENC_RC_PARAM_S stRcPara;
  VENC_ROI_ATTR_S astRoiAttr[8];
  VENC_SUPERFRAME_CFG_S super_frame;
  RK_BOOL bFullFunc; // Used to distinguish jpeg or jpeg light
} RkmediaVencAttr;

typedef struct _RkmediaVIAttr {
  VI_CHN_ATTR_S attr;
} RkmediaVIAttr;

typedef struct _RkmediaVPAttr {
  VP_CHN_ATTR_S attr;
} RkmediaVPAttr;

typedef struct _RkmediaAIAttr {
  AI_CHN_ATTR_S attr;
} RkmediaAIAttr;

typedef struct _RkmediaAOAttr {
  AO_CHN_ATTR_S attr;
} RkmediaAOAttr;

typedef struct _RkmediaAENCAttr {
  AENC_CHN_ATTR_S attr;
} RkmediaAENCAttr;

typedef struct _RkmediaADECAttr {
  ADEC_CHN_ATTR_S attr;
} RkmediaADECAttr;

typedef struct _RkmediaVDECAttr {
  VDEC_CHN_ATTR_S attr;
} RkmediaVDECAttr;

typedef VO_CHN_ATTR_S RkmediaVOAttr;

typedef struct _RkmediaChannel {
  MOD_ID_E mode_id;
  RK_U16 chn_id;
  std::atomic<CHN_STATUS> status{CHN_STATUS_CLOSED};
  std::shared_ptr<easymedia::Flow> rkmedia_flow;
  // Some functions need a pipeline to complete,
  // the first Flow is placed in rkmedia_flow,
  // and other flows are placed in rkmedia_flow_list for management.
  // For example:
  // vi flow --> venc flow --> file save flow
  // rkmedia_flow : vi flow
  // rkmedia_flow_list : venc flow : file save flow.
  std::list<std::shared_ptr<easymedia::Flow>> rkmedia_flow_list;
  std::atomic<OutCbFunc> out_cb{nullptr};
  std::string device_node;

  union {
    RkmediaVIAttr vi_attr;
    RkmediaVPAttr vp_attr;
    RkmediaVencAttr venc_attr;
    RGA_ATTR_S rga_attr;
    RkmediaAIAttr ai_attr;
    RkmediaAOAttr ao_attr;
    RkmediaAENCAttr aenc_attr;
    struct {
      RK_U32 u32Width;
      RK_U32 u32Height;
    } md_attr;
    RkmediaADECAttr adec_attr;
    RkmediaVOAttr vo_attr;
    RkmediaVDECAttr vdec_attr;
  };

  RK_S16 bind_ref_pre;
  RK_S16 bind_ref_nxt;
  std::mutex buffer_list_mtx;
  std::condition_variable buffer_list_cond;
  bool buffer_list_quit;
  int wake_fd[2] = {-1, -1};
  uint64_t buffer_epoch = 0;
  std::list<MEDIA_BUFFER> buffer_list;
  // protect by g_xxx_mtx.
  std::atomic<CHN_OUT_CB_STATUS> rkmedia_out_cb_status{CHN_OUT_CB_INIT};
  std::atomic<RK_U32> buffer_depth{2};
  std::atomic<RK_U32> outstanding{0};
  // Synchronous submissions can invoke the application before returning.
  unsigned active_sends = 0;
  std::condition_variable sends_done;

  // used for venc osd.
  RK_BOOL bColorTblInit;
  // Enabling dichotomy will speed up the search for the color table,
  // but will sort the color table set by the user in ascending order.
  RK_BOOL bColorDichotomyEnable;
  // 256 color table
  RK_U32 u32ArgbColorTbl[256];

  // used for region luma.
  std::mutex luma_buf_mtx;
  std::condition_variable luma_buf_cond;
  uint64_t luma_epoch = 0;
  bool luma_buf_quit;
  bool luma_buf_start;
  std::shared_ptr<easymedia::MediaBuffer> luma_rkmedia_buf;
} RkmediaChannel;

RkmediaChannel g_vi_chns[VI_MAX_CHN_NUM];
std::mutex g_vi_mtx;

RkmediaChannel g_vp_chns[VP_MAX_CHN_NUM];
std::mutex g_vp_mtx;

RkmediaChannel g_venc_chns[VENC_MAX_CHN_NUM];
std::mutex g_venc_mtx;

RkmediaChannel g_ai_chns[AI_MAX_CHN_NUM];
std::mutex g_ai_mtx;

RkmediaChannel g_ao_chns[AO_MAX_CHN_NUM];
std::mutex g_ao_mtx;

RkmediaChannel g_aenc_chns[AENC_MAX_CHN_NUM];
std::mutex g_aenc_mtx;

RkmediaChannel g_algo_md_chns[ALGO_MD_MAX_CHN_NUM];
std::mutex g_algo_md_mtx;

RkmediaChannel g_algo_od_chns[ALGO_OD_MAX_CHN_NUM];
std::mutex g_algo_od_mtx;

RkmediaChannel g_rga_chns[RGA_MAX_CHN_NUM];
std::mutex g_rga_mtx;

RkmediaChannel g_adec_chns[ADEC_MAX_CHN_NUM];
std::mutex g_adec_mtx;

RkmediaChannel g_vo_chns[VO_MAX_CHN_NUM];
std::mutex g_vo_mtx;

RkmediaChannel g_vdec_chns[VDEC_MAX_CHN_NUM];
std::mutex g_vdec_mtx;

typedef struct VideoMixDevice_ {
  RK_BOOL bInit;
  RK_U16 u16Fps;
  RK_U16 u16ChnCnt;
  RK_U32 width, height;
  RECT_S stSrcRect[VMIX_MAX_CHN_NUM];
  RECT_S stDstRect[VMIX_MAX_CHN_NUM];
  std::shared_ptr<easymedia::Flow> rkmedia_flow;
  RK_U16 u16RefCnt;
  std::mutex VmMtx;
  RkmediaChannel VmChns[VMIX_MAX_CHN_NUM];
} VideoMixDevice;
VideoMixDevice g_vmix_dev[VMIX_MAX_DEV_NUM];

RkmediaChannel g_muxer_chns[MUXER_MAX_CHN_NUM];
std::mutex g_muxer_mtx;

static unsigned char g_sys_init;


#ifdef RKMEDIA_RKRGA_ENABLED
static int get_rga_format(PixelFormat f) {
  static std::map<PixelFormat, int> rga_format_map = {
      {PIX_FMT_YUV420P, RK_FORMAT_YCbCr_420_P},
      {PIX_FMT_NV12, RK_FORMAT_YCbCr_420_SP},
      {PIX_FMT_NV21, RK_FORMAT_YCrCb_420_SP},
      {PIX_FMT_YUV422P, RK_FORMAT_YCbCr_422_P},
      {PIX_FMT_NV16, RK_FORMAT_YCbCr_422_SP},
      {PIX_FMT_NV61, RK_FORMAT_YCrCb_422_SP},
      {PIX_FMT_YUYV422, RK_FORMAT_YUYV_422},
      {PIX_FMT_UYVY422, RK_FORMAT_UYVY_422},
      {PIX_FMT_RGB565, RK_FORMAT_RGB_565},
      {PIX_FMT_BGR565, -1},
      {PIX_FMT_RGB888, RK_FORMAT_BGR_888},
      {PIX_FMT_BGR888, RK_FORMAT_RGB_888},
      {PIX_FMT_ARGB8888, RK_FORMAT_BGRA_8888},
      {PIX_FMT_ABGR8888, RK_FORMAT_RGBA_8888}};
  auto it = rga_format_map.find(f);
  if (it != rga_format_map.end())
    return it->second;
  return -1;
}
#endif

// The descriptor is readable while the queue is non-empty. A single token
// avoids blocking a producer on pipe capacity for large configured depths.
static void SignalQueue(RkmediaChannel &channel, bool ready) {
  const int fd = channel.wake_fd[ready ? 1 : 0];
  if (fd < 0)
    return;
  int token = 0;
  ssize_t result;
  do {
    result = ready ? write(fd, &token, sizeof(token))
                   : read(fd, &token, sizeof(token));
  } while (result < 0 && errno == EINTR);
  if (result < 0 && errno != EAGAIN)
    RKMEDIA_LOGE("Queue notification failed: %s\n", strerror(errno));
}

static void RkmediaChnPushBuffer(RkmediaChannel *channel, MEDIA_BUFFER buffer) {
  {
    std::lock_guard<std::mutex> guard(channel->buffer_list_mtx);
    if (!channel->buffer_list_quit) {
      // FlowOutputCallback already reserved a slot in outstanding. Lowering
      // the depth limits new reservations without dropping queued packets.
      channel->buffer_list.push_back(buffer);
      if (channel->buffer_list.size() == 1)
        SignalQueue(*channel, true);
      channel->buffer_list_cond.notify_one();
      return;
    }
  }
  RK_MPI_MB_ReleaseBuffer(buffer);
}

static MEDIA_BUFFER RkmediaChnPopBuffer(RkmediaChannel *channel, RK_S32 timeout,
                                        uint64_t epoch) {
  std::unique_lock<std::mutex> guard(channel->buffer_list_mtx);
  const auto ready = [channel, epoch] {
    return channel->buffer_epoch != epoch || channel->buffer_list_quit ||
           !channel->buffer_list.empty();
  };
  if (timeout < 0)
    channel->buffer_list_cond.wait(guard, ready);
  else if (timeout > 0)
    channel->buffer_list_cond.wait_for(guard, std::chrono::milliseconds(timeout),
                                       ready);

  if (channel->buffer_epoch != epoch || channel->buffer_list.empty())
    return nullptr;
  auto mb = channel->buffer_list.front();
  channel->buffer_list.pop_front();
  if (channel->buffer_list.empty())
    SignalQueue(*channel, false);
  return mb;
}

static uint64_t RkmediaChnInitBuffer(RkmediaChannel *channel) {
  std::lock_guard<std::mutex> guard(channel->buffer_list_mtx);
  channel->buffer_list_quit = false;
  return channel->buffer_epoch;
}

static void RkmediaChnClearBuffer(RkmediaChannel *channel) {
  std::list<MEDIA_BUFFER> retired;
  {
    std::lock_guard<std::mutex> guard(channel->buffer_list_mtx);
    if (!channel->buffer_list.empty())
      SignalQueue(*channel, false);
    retired.swap(channel->buffer_list);
    channel->buffer_list_quit = true;
    ++channel->buffer_epoch;
  }
  channel->buffer_list_cond.notify_all();
  for (auto buffer : retired)
    RK_MPI_MB_ReleaseBuffer(buffer);
}

/********************************************************************
 * SYS Ctrl api
 ********************************************************************/
static void Reset_Channel_Table(RkmediaChannel *tbl, int cnt, MOD_ID_E mid) {
  for (int i = 0; i < cnt; i++) {
    tbl[i].mode_id = mid;
    tbl[i].chn_id = i;
    tbl[i].status = CHN_STATUS_CLOSED;
    tbl[i].out_cb = nullptr;
    tbl[i].bind_ref_pre = 0;
    tbl[i].bind_ref_nxt = 0;
    tbl[i].bColorTblInit = RK_FALSE;
    tbl[i].bColorDichotomyEnable = RK_FALSE;
    memset(tbl[i].u32ArgbColorTbl, 0, sizeof(tbl[i].u32ArgbColorTbl));
    tbl[i].buffer_depth = 2;
  }
}

RK_S32 RK_MPI_SYS_Init() {
  static std::mutex init_mutex;
  std::lock_guard<std::mutex> lock(init_mutex);
  if (g_sys_init)
    return -RK_ERR_SYS_OP_REPEAT;

  LOG_INIT();

  Reset_Channel_Table(g_vi_chns, VI_MAX_CHN_NUM, RK_ID_VI);
  Reset_Channel_Table(g_vp_chns, VP_MAX_CHN_NUM, RK_ID_VP);
  Reset_Channel_Table(g_venc_chns, VENC_MAX_CHN_NUM, RK_ID_VENC);
  Reset_Channel_Table(g_ai_chns, AI_MAX_CHN_NUM, RK_ID_AI);
  Reset_Channel_Table(g_aenc_chns, AENC_MAX_CHN_NUM, RK_ID_AENC);
  Reset_Channel_Table(g_ao_chns, AO_MAX_CHN_NUM, RK_ID_AO);
  Reset_Channel_Table(g_algo_md_chns, ALGO_MD_MAX_CHN_NUM, RK_ID_ALGO_MD);
  Reset_Channel_Table(g_algo_od_chns, ALGO_OD_MAX_CHN_NUM, RK_ID_ALGO_OD);
  Reset_Channel_Table(g_rga_chns, RGA_MAX_CHN_NUM, RK_ID_RGA);
  Reset_Channel_Table(g_adec_chns, ADEC_MAX_CHN_NUM, RK_ID_ADEC);
  Reset_Channel_Table(g_vo_chns, VO_MAX_CHN_NUM, RK_ID_VO);
  Reset_Channel_Table(g_vdec_chns, VDEC_MAX_CHN_NUM, RK_ID_VDEC);
  Reset_Channel_Table(g_muxer_chns, MUXER_MAX_CHN_NUM, RK_ID_MUXER);

  // init video mixer device
  for (RK_U16 i = 0; i < VMIX_MAX_DEV_NUM; i++) {
    g_vmix_dev[i].bInit = RK_FALSE;
    g_vmix_dev[i].u16ChnCnt = 0;
    g_vmix_dev[i].u16RefCnt = 0;
    Reset_Channel_Table(g_vmix_dev[i].VmChns, VMIX_MAX_CHN_NUM, RK_ID_VMIX);
  }

  g_sys_init = 1; // init sucess.
  return RK_ERR_SYS_OK;
}

RK_VOID RK_MPI_SYS_DumpChn(MOD_ID_E enModId) {
  RK_U16 u16ChnMaxCnt = 0;
  RkmediaChannel *pChns = NULL;

  if (enModId == RK_ID_VMIX) {
    RKMEDIA_LOGI("\nDump Mode:%d:\n", enModId);
    for (RK_U16 j = 0; j < VMIX_MAX_DEV_NUM; j++) {
      std::lock_guard<std::mutex> guard(g_vmix_dev[j].VmMtx);
      RKMEDIA_LOGI("Dump VMIX Device[%d]: Init:%d, refcnt:%d\n", j,
                   g_vmix_dev[j].bInit, g_vmix_dev[j].u16RefCnt);
      pChns = g_vmix_dev[j].VmChns;
      for (RK_U16 i = 0; i < g_vmix_dev[j].u16ChnCnt; i++) {
        RKMEDIA_LOGI("  Chn[%d]->status:%d\n", i, pChns[i].status.load());
        RKMEDIA_LOGI("  Chn[%d]->bind_ref_pre:%d\n", i, pChns[i].bind_ref_pre);
        RKMEDIA_LOGI("  Chn[%d]->bind_ref_nxt:%d\n", i, pChns[i].bind_ref_nxt);
        // RKMEDIA_LOGI("  Chn[%d]->output_cb:%p\n", i, reinterpret_cast<void *>(pChns[i].out_cb.load()));
      }
    }

    return;
  }

  switch (enModId) {
  case RK_ID_VI:
    u16ChnMaxCnt = VI_MAX_CHN_NUM;
    pChns = g_vi_chns;
    break;
  case RK_ID_VP:
    u16ChnMaxCnt = VP_MAX_CHN_NUM;
    pChns = g_vp_chns;
    break;
  case RK_ID_VENC:
    u16ChnMaxCnt = VENC_MAX_CHN_NUM;
    pChns = g_venc_chns;
    break;
  case RK_ID_RGA:
    u16ChnMaxCnt = RGA_MAX_CHN_NUM;
    pChns = g_rga_chns;
    break;
  default:
    RKMEDIA_LOGE("To do...\n");
    return;
  }

  RKMEDIA_LOGI("Dump Mode:%d:\n", enModId);
  for (RK_U16 i = 0; i < u16ChnMaxCnt; i++) {
    RKMEDIA_LOGI("  Chn[%d]->status:%d\n", i, pChns[i].status.load());
    RKMEDIA_LOGI("  Chn[%d]->bind_ref_pre:%d\n", i, pChns[i].bind_ref_pre);
    RKMEDIA_LOGI("  Chn[%d]->bind_ref_nxt:%d\n", i, pChns[i].bind_ref_nxt);
    RKMEDIA_LOGI("  Chn[%d]->output_cb:%p\n", i, reinterpret_cast<void *>(pChns[i].out_cb.load()));
  }
}

// Check descriptors before logging or indexing a module's channel table.
static bool ValidChannel(const MPP_CHN_S *chn) {
  if (!chn || chn->s32ChnId < 0)
    return false;

  switch (chn->enModId) {
  case RK_ID_VI:
    return chn->s32ChnId < VI_MAX_CHN_NUM;
  case RK_ID_VP:
    return chn->s32ChnId < VP_MAX_CHN_NUM;
  case RK_ID_VENC:
    return chn->s32ChnId < VENC_MAX_CHN_NUM;
  case RK_ID_VDEC:
    return chn->s32ChnId < VDEC_MAX_CHN_NUM;
  case RK_ID_VO:
    return chn->s32ChnId < VO_MAX_CHN_NUM;
  case RK_ID_AI:
    return chn->s32ChnId < AI_MAX_CHN_NUM;
  case RK_ID_AO:
    return chn->s32ChnId < AO_MAX_CHN_NUM;
  case RK_ID_AENC:
    return chn->s32ChnId < AENC_MAX_CHN_NUM;
  case RK_ID_ADEC:
    return chn->s32ChnId < ADEC_MAX_CHN_NUM;
  case RK_ID_ALGO_MD:
    return chn->s32ChnId < ALGO_MD_MAX_CHN_NUM;
  case RK_ID_ALGO_OD:
    return chn->s32ChnId < ALGO_OD_MAX_CHN_NUM;
  case RK_ID_RGA:
    return chn->s32ChnId < RGA_MAX_CHN_NUM;
  case RK_ID_MUXER:
    return chn->s32ChnId < MUXER_MAX_CHN_NUM;
  case RK_ID_VMIX:
    return chn->s32DevId >= 0 && chn->s32DevId < VMIX_MAX_DEV_NUM &&
           chn->s32ChnId < VMIX_MAX_CHN_NUM;
  default:
    return false;
  }
}

RK_S32 RK_MPI_SYS_Bind(const MPP_CHN_S *pstSrcChn,
                       const MPP_CHN_S *pstDestChn) {
  std::shared_ptr<easymedia::Flow> src;
  std::shared_ptr<easymedia::Flow> sink;
  RkmediaChannel *src_chn = NULL;
  RkmediaChannel *dst_chn = NULL;
  std::mutex *src_mutex = NULL;
  std::mutex *dst_mutex = NULL;
  RK_S32 src_out_idx = 0;
  RK_S32 dst_in_idx = 0;

  if (!ValidChannel(pstSrcChn) || !ValidChannel(pstDestChn))
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  RKMEDIA_LOGI("%s: Bind Mode[%s]:Chn[%d] to Mode[%s]:Chn[%d]...\n", __func__,
               ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId,
               ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);

  switch (pstSrcChn->enModId) {
  case RK_ID_VI:
    src = g_vi_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_vi_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_vi_mtx;
    break;
  case RK_ID_VENC:
    src = g_venc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_venc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_venc_mtx;
    break;
  case RK_ID_AI:
    src = g_ai_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_ai_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_ai_mtx;
    break;
  case RK_ID_AENC:
    src = g_aenc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_aenc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_aenc_mtx;
    break;
  case RK_ID_RGA:
    src = g_rga_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_rga_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_rga_mtx;
    break;
  case RK_ID_ADEC:
    src = g_adec_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_adec_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_adec_mtx;
    break;
  case RK_ID_VDEC:
    src = g_vdec_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_vdec_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_vdec_mtx;
    break;
  case RK_ID_VMIX:
    src = g_vmix_dev[pstSrcChn->s32DevId].rkmedia_flow;
    src_mutex = &g_vmix_dev[pstSrcChn->s32DevId].VmMtx;
    break;
  default:
    return -RK_ERR_SYS_NOT_SUPPORT;
  }

  if ((pstSrcChn->enModId != RK_ID_VMIX) &&
      (!src_chn || (src_chn->status < CHN_STATUS_OPEN) || !src)) {
    RKMEDIA_LOGE("%s Src Mode[%s]:Chn[%d] is not ready!\n", __func__,
                 ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId);
    return -RK_ERR_SYS_NOTREADY;
  }

  switch (pstDestChn->enModId) {
  case RK_ID_VENC:
    sink = g_venc_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_venc_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_venc_mtx;
    break;
  case RK_ID_AO:
    sink = g_ao_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_ao_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_ao_mtx;
    break;
  case RK_ID_AENC:
    sink = g_aenc_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_aenc_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_aenc_mtx;
    break;
  case RK_ID_ALGO_MD:
    sink = g_algo_md_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_algo_md_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_algo_md_mtx;
    break;
  case RK_ID_ALGO_OD:
    sink = g_algo_od_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_algo_od_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_algo_od_mtx;
    break;
  case RK_ID_RGA:
    sink = g_rga_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_rga_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_rga_mtx;
    break;
  case RK_ID_ADEC:
    sink = g_adec_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_adec_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_adec_mtx;
    break;
  case RK_ID_VO:
    sink = g_vo_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_vo_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_vo_mtx;
    break;
  case RK_ID_VP:
    sink = g_vp_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_vp_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_vp_mtx;
    break;
  case RK_ID_VDEC:
    sink = g_vdec_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_vdec_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_vdec_mtx;
    break;
  case RK_ID_VMIX:
    sink = g_vmix_dev[pstDestChn->s32DevId]
               .VmChns[pstDestChn->s32ChnId]
               .rkmedia_flow;
    dst_chn = &g_vmix_dev[pstDestChn->s32DevId].VmChns[pstDestChn->s32ChnId];
    dst_mutex = &g_vmix_dev[pstDestChn->s32DevId].VmMtx;
    dst_in_idx = pstDestChn->s32ChnId;
    break;
  default:
    return -RK_ERR_SYS_NOT_SUPPORT;
  }

  if ((!dst_chn || (dst_chn->status < CHN_STATUS_OPEN) || !sink)) {
    RKMEDIA_LOGE("%s Dst Mode[%s]:Chn[%d] is not ready!\n", __func__,
                 ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);
    return -RK_ERR_SYS_NOTREADY;
  }

  src_mutex->lock();
  // Rkmedia flow bind
  if (!src->AddDownFlow(sink, src_out_idx, dst_in_idx)) {
    src_mutex->unlock();
    RKMEDIA_LOGE(
        "%s Mode[%s]:Chn[%d]:Out[%d] -> Mode[%s]:Chn[%d]:In[%d] failed!\n",
        __func__, ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId,
        src_out_idx, ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId,
        dst_in_idx);
    return -RK_ERR_SYS_NOTREADY;
  }

  if (pstSrcChn->enModId == RK_ID_VMIX) {
    RK_U16 u16ChnMaxCnt = g_vmix_dev[pstSrcChn->s32DevId].u16ChnCnt;
    for (RK_S32 i = 0; i < u16ChnMaxCnt; i++) {
      src_chn = &g_vmix_dev[pstSrcChn->s32DevId].VmChns[i];
      if (src_chn->status != CHN_STATUS_OPEN) {
        RKMEDIA_LOGW("%s: SrcChn:VMIX[%d]:Chn[x] status(%d) invalid!\n",
                     __func__, pstSrcChn->s32DevId, src_chn->status.load());
      } else {
        src_chn->status = CHN_STATUS_BIND;
        src_chn->bind_ref_nxt++;
      }
      if ((src_chn->rkmedia_out_cb_status == CHN_OUT_CB_INIT) ||
          (src_chn->rkmedia_out_cb_status == CHN_OUT_CB_CLOSE)) {
        RKMEDIA_LOGD("%s: disable rkmedia flow output callback!\n", __func__);
        src_chn->rkmedia_out_cb_status = CHN_OUT_CB_CLOSE;
        src->SetOutputCallBack(NULL, NULL);
        RkmediaChnClearBuffer(src_chn);
      }
    }
  } else {
    if ((src_chn->rkmedia_out_cb_status == CHN_OUT_CB_INIT) ||
        (src_chn->rkmedia_out_cb_status == CHN_OUT_CB_CLOSE)) {
      RKMEDIA_LOGD("%s: disable rkmedia flow output callback!\n", __func__);
      src_chn->rkmedia_out_cb_status = CHN_OUT_CB_CLOSE;
      src->SetOutputCallBack(NULL, NULL);
      RkmediaChnClearBuffer(src_chn);
    }

    // change status frome OPEN to BIND.
    src_chn->status = CHN_STATUS_BIND;
    src_chn->bind_ref_nxt++;
  }

  src_mutex->unlock();

  dst_mutex->lock();
  dst_chn->status = CHN_STATUS_BIND;
  dst_chn->bind_ref_pre++;
  dst_mutex->unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_SYS_UnBind(const MPP_CHN_S *pstSrcChn,
                         const MPP_CHN_S *pstDestChn) {
  std::shared_ptr<easymedia::Flow> src;
  std::shared_ptr<easymedia::Flow> sink;
  RkmediaChannel *src_chn = NULL;
  RkmediaChannel *dst_chn = NULL;
  std::mutex *src_mutex = NULL;
  std::mutex *dst_mutex = NULL;

  if (!ValidChannel(pstSrcChn) || !ValidChannel(pstDestChn))
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  RKMEDIA_LOGI("%s: UnBind Mode[%s]:Chn[%d] to Mode[%s]:Chn[%d]...\n", __func__,
               ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId,
               ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);

  switch (pstSrcChn->enModId) {
  case RK_ID_VI:
    src = g_vi_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_vi_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_vi_mtx;
    break;
  case RK_ID_VENC:
    src = g_venc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_venc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_venc_mtx;
    break;
  case RK_ID_AI:
    src = g_ai_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_ai_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_ai_mtx;
    break;
  case RK_ID_AENC:
    src = g_aenc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_aenc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_aenc_mtx;
    break;
  case RK_ID_RGA:
    src = g_rga_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_rga_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_rga_mtx;
    break;
  case RK_ID_ADEC:
    src = g_adec_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_adec_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_adec_mtx;
    break;
  case RK_ID_VDEC:
    src = g_vdec_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_vdec_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_vdec_mtx;
    break;
  case RK_ID_VMIX:
    src = g_vmix_dev[pstSrcChn->s32DevId].rkmedia_flow;
    src_mutex = &g_vmix_dev[pstSrcChn->s32DevId].VmMtx;
    break;
  default:
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  }

  if (!src) {
    RKMEDIA_LOGE("%s Src Mode[%s]:Chn[%d]: flow is null!\n", __func__,
                 ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId);
    return -RK_ERR_SYS_ERR_STATUS;
  }

  if (pstSrcChn->enModId != RK_ID_VMIX) {
    if (!src_chn) {
      RKMEDIA_LOGE("%s Src Mode[%s]:Chn[%d]: chn is null!\n", __func__,
                   ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId);
      return -RK_ERR_SYS_ERR_STATUS;
    }

    if (src_chn->status != CHN_STATUS_BIND)
      return -RK_ERR_SYS_NOT_PERM;

    if (src_chn->bind_ref_nxt <= 0) {
      RKMEDIA_LOGE("%s Src Mode[%s]:Chn[%d]: nxt-ref:%d\n", __func__,
                   ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId,
                   src_chn->bind_ref_nxt);
      return -RK_ERR_SYS_ERR_STATUS;
    }
  }

  switch (pstDestChn->enModId) {
  case RK_ID_VENC:
    sink = g_venc_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_venc_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_venc_mtx;
    break;
  case RK_ID_AO:
    sink = g_ao_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_ao_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_ao_mtx;
    break;
  case RK_ID_AENC:
    sink = g_aenc_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_aenc_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_aenc_mtx;
    break;
  case RK_ID_ALGO_MD:
    sink = g_algo_md_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_algo_md_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_algo_md_mtx;
    break;
  case RK_ID_ALGO_OD:
    sink = g_algo_od_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_algo_od_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_algo_od_mtx;
    break;
  case RK_ID_RGA:
    sink = g_rga_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_rga_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_rga_mtx;
    break;
  case RK_ID_ADEC:
    sink = g_adec_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_adec_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_adec_mtx;
    break;
  case RK_ID_VO:
    sink = g_vo_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_vo_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_vo_mtx;
    break;
  case RK_ID_VP:
    sink = g_vp_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_vp_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_vp_mtx;
    break;
  case RK_ID_VDEC:
    sink = g_vdec_chns[pstDestChn->s32ChnId].rkmedia_flow;
    dst_chn = &g_vdec_chns[pstDestChn->s32ChnId];
    dst_mutex = &g_vdec_mtx;
    break;
  case RK_ID_VMIX:
    sink = g_vmix_dev[pstDestChn->s32DevId]
               .VmChns[pstDestChn->s32ChnId]
               .rkmedia_flow;
    dst_chn = &g_vmix_dev[pstDestChn->s32DevId].VmChns[pstDestChn->s32ChnId];
    dst_mutex = &g_vmix_dev[pstDestChn->s32DevId].VmMtx;
    break;
  default:
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  }

  if (!sink) {
    RKMEDIA_LOGE("%s Dst Mode[%s]:Chn[%d]: flow is null!\n", __func__,
                 ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);
    return -RK_ERR_SYS_ERR_STATUS;
  }

  if (!dst_chn) {
    RKMEDIA_LOGE("%s Dst Mode[%s]:Chn[%d]: chn is null!\n", __func__,
                 ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);
    return -RK_ERR_SYS_ERR_STATUS;
  }

  if ((dst_chn->status != CHN_STATUS_BIND))
    return -RK_ERR_SYS_NOT_PERM;

  if ((dst_chn->bind_ref_pre <= 0) || (!sink)) {
    RKMEDIA_LOGE("%s Dst Mode[%s]:Chn[%d](pre-ref:%d):Serious error status!\n",
                 __func__, ModIdToString(pstDestChn->enModId),
                 pstDestChn->s32ChnId, dst_chn->bind_ref_pre);
    return -RK_ERR_SYS_ERR_STATUS;
  }

  src_mutex->lock();
  // Rkmedia flow unbind
  src->RemoveDownFlow(sink);
  if (pstSrcChn->enModId == RK_ID_VMIX) {
    RK_U16 u16ChnMaxCnt = g_vmix_dev[pstSrcChn->s32DevId].u16ChnCnt;
    for (RK_S32 i = 0; i < u16ChnMaxCnt; i++) {
      src_chn = &g_vmix_dev[pstSrcChn->s32DevId].VmChns[i];
      if (src_chn->status != CHN_STATUS_BIND) {
        RKMEDIA_LOGW("%s: SrcChn:VMIX[%d]:Chn[X] status(%d) invalid!\n",
                     __func__, pstSrcChn->s32DevId, src_chn->status.load());
        continue;
      }
      src_chn->bind_ref_nxt--;
      // change status frome BIND to OPEN.
      if ((src_chn->bind_ref_nxt <= 0) && (src_chn->bind_ref_pre <= 0)) {
        src_chn->status = CHN_STATUS_OPEN;
        src_chn->bind_ref_pre = 0;
        src_chn->bind_ref_nxt = 0;
      }
    }
  } else {
    src_chn->bind_ref_nxt--;
    // change status frome BIND to OPEN.
    if ((src_chn->bind_ref_nxt <= 0) && (src_chn->bind_ref_pre <= 0)) {
      src_chn->status = CHN_STATUS_OPEN;
      src_chn->bind_ref_pre = 0;
      src_chn->bind_ref_nxt = 0;
    }
  }
  src_mutex->unlock();

  dst_mutex->lock();
  dst_chn->bind_ref_pre--;
  // change status frome BIND to OPEN.
  if ((dst_chn->bind_ref_nxt <= 0) && (dst_chn->bind_ref_pre <= 0)) {
    dst_chn->status = CHN_STATUS_OPEN;
    dst_chn->bind_ref_pre = 0;
    dst_chn->bind_ref_nxt = 0;
  }
  dst_mutex->unlock();

  return RK_ERR_SYS_OK;
}

static MB_TYPE_E GetBufferType(RkmediaChannel *target_chn) {
  MB_TYPE_E type = (MB_TYPE_E)0;

  if (!target_chn)
    return type;

  switch (target_chn->mode_id) {
  case RK_ID_VI:
    type = target_chn->vi_attr.attr.enPixFmt == IMAGE_TYPE_JPEG
               ? MB_TYPE_JPEG
               : MB_TYPE_IMAGE;
    break;
  case RK_ID_VP:
  case RK_ID_RGA:
  case RK_ID_VDEC:
  case RK_ID_VMIX:
    type = MB_TYPE_IMAGE;
    break;
  case RK_ID_VENC:
    if (target_chn->venc_attr.attr.stVencAttr.enType == RK_CODEC_TYPE_H264)
      type = MB_TYPE_H264;
    else if (target_chn->venc_attr.attr.stVencAttr.enType == RK_CODEC_TYPE_H265)
      type = MB_TYPE_H265;
    else if (target_chn->venc_attr.attr.stVencAttr.enType ==
             RK_CODEC_TYPE_MJPEG)
      type = MB_TYPE_MJPEG;
    else if (target_chn->venc_attr.attr.stVencAttr.enType == RK_CODEC_TYPE_JPEG)
      type = MB_TYPE_JPEG;
    break;
  case RK_ID_AI:
  case RK_ID_AENC:
  case RK_ID_ADEC:
    type = MB_TYPE_AUDIO;
    break;
  default:
    break;
  }

  return type;
}

// A worker cannot wait for itself. Track nested output callbacks too.
struct OutputCallbackScope {
  explicit OutputCallbackScope(RkmediaChannel *ch) : channel(ch), previous(top) {
    top = this;
  }
  ~OutputCallbackScope() { top = previous; }
  static bool Contains(RkmediaChannel *ch) {
    for (auto *frame = top; frame; frame = frame->previous)
      if (frame->channel == ch)
        return true;
    return false;
  }
  RkmediaChannel *channel;
  OutputCallbackScope *previous;
  static thread_local OutputCallbackScope *top;
};

thread_local OutputCallbackScope *OutputCallbackScope::top = nullptr;

static void
FlowOutputCallback(void *handle,
                   std::shared_ptr<easymedia::MediaBuffer> rkmedia_mb) {
  if (!rkmedia_mb)
    return;

  if (!handle) {
    RKMEDIA_LOGE("%s without handle!\n", __func__);
    return;
  }

  RkmediaChannel *target_chn = (RkmediaChannel *)handle;
  if (target_chn->status < CHN_STATUS_OPEN) {
    RKMEDIA_LOGE("%s chn[mode:%d] in status[%d] should not call output "
                 "callback!\n",
                 __func__, target_chn->mode_id, target_chn->status.load());
    return;
  }

  if (target_chn->mode_id == RK_ID_VI) {
    std::unique_lock<std::mutex> lck(target_chn->luma_buf_mtx);
    if (!target_chn->luma_buf_quit && target_chn->luma_buf_start &&
        rkmedia_mb->GetType() == Type::Image)
      target_chn->luma_rkmedia_buf = rkmedia_mb;
    target_chn->luma_buf_cond.notify_all();
    // Generally, after the previous Chn is bound to the next stage,
    // FlowOutputCallback will be disabled. Because the VI needs to
    // calculate the brightness, the VI still retains the FlowOutputCallback
    // after binding the lower-level Chn.
    if (target_chn->vi_attr.attr.enWorkMode == VI_WORK_MODE_LUMA_ONLY ||
        target_chn->rkmedia_out_cb_status == CHN_OUT_CB_LUMA)
      return;
  }

  auto &outstanding = target_chn->outstanding;
  RK_U32 depth = outstanding.load(std::memory_order_relaxed);
  if (depth >= target_chn->buffer_depth.load(std::memory_order_relaxed))
    return;

  MB_TYPE_E mb_type = GetBufferType(target_chn);
  if (mb_type == MB_TYPE_IMAGE && rkmedia_mb->GetType() != Type::Image)
    return;

  MEDIA_BUFFER_IMPLE *mb = new MEDIA_BUFFER_IMPLE;
  if (!mb) {
    RKMEDIA_LOGE("%s Mode[%s]:Chn[%d] no space left for new mb!\n", __func__,
                 ModIdToString(target_chn->mode_id), target_chn->chn_id);
    return;
  }
  mb->ptr = rkmedia_mb->GetPtr();
  mb->fd = rkmedia_mb->GetFD();
  mb->size = rkmedia_mb->GetValidSize();
  mb->rkmedia_mb = rkmedia_mb;
  mb->mode_id = target_chn->mode_id;
  mb->chn_id = target_chn->chn_id;
  mb->timestamp = (RK_U64)rkmedia_mb->GetUSTimeStamp();
  mb->type = mb_type;
  if ((mb_type == MB_TYPE_H264) || (mb_type == MB_TYPE_H265)) {
    mb->flag = (rkmedia_mb->GetUserFlag() & MediaBuffer::kIntra)
                   ? VENC_NALU_IDRSLICE
                   : VENC_NALU_PSLICE;
    mb->tsvc_level = rkmedia_mb->GetTsvcLevel();
  } else {
    mb->flag = 0;
    mb->tsvc_level = 0;
  }
  if (mb_type == MB_TYPE_IMAGE) {
    easymedia::ImageBuffer *rkmedia_ib =
        static_cast<easymedia::ImageBuffer *>(rkmedia_mb.get());
    mb->stImageInfo.u32Width = rkmedia_ib->GetWidth();
    mb->stImageInfo.u32Height = rkmedia_ib->GetHeight();
    mb->stImageInfo.u32HorStride = rkmedia_ib->GetVirWidth();
    mb->stImageInfo.u32VerStride = rkmedia_ib->GetVirHeight();
    const char *format = PixFmtToString(rkmedia_ib->GetPixelFormat());
    mb->stImageInfo.enImgType = format ? StringToImageType(format) : IMAGE_TYPE_UNKNOW;
  }

  // Reserve one slot per delivered handle. A concurrent callback may have
  // filled the last slot while the metadata was being assembled.
  do {
    if (depth >= target_chn->buffer_depth.load(std::memory_order_relaxed)) {
      delete mb;
      return;
    }
  } while (!outstanding.compare_exchange_weak(depth, depth + 1,
                                             std::memory_order_relaxed));
  mb->outstanding = &outstanding;

  // RK_MPI_SYS_GetMediaBuffer and output callback function,
  // can only choose one.
  if (auto callback = target_chn->out_cb.load()) {
    OutputCallbackScope scope(target_chn);
    callback(mb);
  } else {
    RkmediaChnPushBuffer(target_chn, mb);
  }
}

RK_S32 RK_MPI_SYS_RegisterOutCb(const MPP_CHN_S *pstChn, OutCbFunc cb) {
  if (!ValidChannel(pstChn))
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  RkmediaChannel *target_chn = nullptr;
  std::unique_lock<std::mutex> guard;
  if (pstChn->enModId == RK_ID_VI)
    guard = std::unique_lock<std::mutex>(g_vi_mtx);
  else if (pstChn->enModId == RK_ID_VENC)
    guard = std::unique_lock<std::mutex>(g_venc_mtx);
  else if (pstChn->enModId == RK_ID_RGA)
    guard = std::unique_lock<std::mutex>(g_rga_mtx);

  switch (pstChn->enModId) {
  case RK_ID_VI:
    target_chn = &g_vi_chns[pstChn->s32ChnId];
    break;
  case RK_ID_VENC:
    target_chn = &g_venc_chns[pstChn->s32ChnId];
    break;
  case RK_ID_AI:
    target_chn = &g_ai_chns[pstChn->s32ChnId];
    break;
  case RK_ID_AENC:
    target_chn = &g_aenc_chns[pstChn->s32ChnId];
    break;
  case RK_ID_RGA:
    target_chn = &g_rga_chns[pstChn->s32ChnId];
    break;
  case RK_ID_ADEC:
    target_chn = &g_adec_chns[pstChn->s32ChnId];
    break;
  case RK_ID_VO:
    target_chn = &g_vo_chns[pstChn->s32ChnId];
    break;
  case RK_ID_VDEC:
    target_chn = &g_vdec_chns[pstChn->s32ChnId];
    break;
  default:
    return -RK_ERR_SYS_NOT_SUPPORT;
  }

  if (target_chn->status < CHN_STATUS_OPEN)
    return -RK_ERR_SYS_NOTREADY;

  target_chn->out_cb = cb;
  if (cb && (pstChn->enModId == RK_ID_VENC || pstChn->enModId == RK_ID_RGA ||
             pstChn->enModId == RK_ID_VI)) {
    auto &flow = target_chn->rkmedia_flow_list.empty()
                     ? target_chn->rkmedia_flow
                     : target_chn->rkmedia_flow_list.back();
    flow->SetOutputCallBack(target_chn, FlowOutputCallback);
    target_chn->rkmedia_out_cb_status = CHN_OUT_CB_USER;
  }
  return RK_ERR_SYS_OK;
}

// Each delivery retains a single callback/handle pair, even while the
// application replaces the registration or closes and reopens its channel.
struct EventRegistration {
  MOD_ID_E module;
  int id;
  RK_VOID *handle;
  EventCbFunc callback;
};

static thread_local const EventRegistration *active_event = nullptr;

static bool InEvent(MOD_ID_E module, int id) {
  return active_event && active_event->module == module && active_event->id == id;
}

static void FlowEventCallback(void *handle, void *data) {
  auto binding = static_cast<EventRegistration *>(handle);
  if (!binding || !data)
    return;
  auto deliver = [binding](void *event) {
    auto previous = active_event;
    active_event = binding;
    binding->callback(binding->handle, event);
    active_event = previous;
  };
  switch (binding->module) {
  case RK_ID_ALGO_MD: {
    auto &src = *static_cast<MoveDetectEvent *>(data);
    if (src.info_cnt > ALGO_MD_ROI_RET_MAX)
      return;
    MD_EVENT_S event{};
    event.u16Cnt = src.info_cnt;
    event.u32Width = src.ori_width;
    event.u32Height = src.ori_height;
    for (int i = 0; i < src.info_cnt; ++i) {
      auto &r = src.data[i];
      event.stRects[i] = {r.x, r.y, r.w, r.h};
    }
    deliver(&event);
    break;
  }
  case RK_ID_ALGO_OD: {
    auto &src = *static_cast<OcclusionDetectEvent *>(data);
    if (src.info_cnt > ALGO_OD_ROI_RET_MAX)
      return;
    OD_EVENT_S event{};
    event.u16Cnt = src.info_cnt;
    event.u32Width = src.img_width;
    event.u32Height = src.img_height;
    for (int i = 0; i < src.info_cnt; ++i) {
      auto &r = src.data[i];
      event.stRects[i] = {r.x, r.y, r.w, r.h};
      event.u16Occlusion[i] = r.occlusion;
    }
    deliver(&event);
    break;
  }
  case RK_ID_MUXER: {
    auto &src = *static_cast<MuxerEvent *>(data);
    MUXER_EVENT_INFO_S event{};
    event.enEvent = static_cast<MUXER_EVENT_E>(src.type);
    if (src.file_name[0]) {
      auto &info = event.unEventInfo.stFileInfo;
      auto len = strnlen(src.file_name, sizeof(src.file_name));
      memcpy(info.asFileName, src.file_name,
             std::min(len, sizeof(info.asFileName) - 1));
      info.u32Duration = src.value;
    }
    deliver(&event);
    break;
  }
  default:
    break;
  }
}

RK_S32 RK_MPI_SYS_RegisterEventCb(const MPP_CHN_S *pstChn, RK_VOID *pHandle,
                                  EventCbFunc cb) {
  if (!ValidChannel(pstChn))
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  int id = pstChn->s32ChnId;
  RkmediaChannel *channel;
  std::mutex *mutex;
  switch (pstChn->enModId) {
  case RK_ID_ALGO_MD:
    channel = &g_algo_md_chns[id];
    mutex = &g_algo_md_mtx;
    break;
  case RK_ID_ALGO_OD:
    channel = &g_algo_od_chns[id];
    mutex = &g_algo_od_mtx;
    break;
  case RK_ID_MUXER:
    channel = &g_muxer_chns[id];
    mutex = &g_muxer_mtx;
    break;
  default:
    return -RK_ERR_SYS_NOT_SUPPORT;
  }
  std::lock_guard<std::mutex> guard(*mutex);
  if (channel->status < CHN_STATUS_OPEN || !channel->rkmedia_flow)
    return -RK_ERR_SYS_NOTREADY;
  if (cb) {
    auto binding = std::make_shared<EventRegistration>(
        EventRegistration{pstChn->enModId, id, pHandle, cb});
    channel->rkmedia_flow->SetOwnedEventCallBack(binding, FlowEventCallback);
  } else {
    channel->rkmedia_flow->SetEventCallBack(nullptr, nullptr);
  }
  return RK_ERR_SYS_OK;
}

// The buffer APIs all use the same channel bounds and serialization lock.
// For a mixer, the public ID denotes its device and output comes from slot 0.
static RkmediaChannel *BufferChannel(MOD_ID_E module, RK_S32 id,
                                     std::mutex *&mutex) {
  if (id < 0)
    return nullptr;
  switch (module) {
  case RK_ID_VI:
    mutex = &g_vi_mtx;
    return id < VI_MAX_CHN_NUM ? &g_vi_chns[id] : nullptr;
  case RK_ID_VENC:
    mutex = &g_venc_mtx;
    return id < VENC_MAX_CHN_NUM ? &g_venc_chns[id] : nullptr;
  case RK_ID_AI:
    mutex = &g_ai_mtx;
    return id < AI_MAX_CHN_NUM ? &g_ai_chns[id] : nullptr;
  case RK_ID_AENC:
    mutex = &g_aenc_mtx;
    return id < AENC_MAX_CHN_NUM ? &g_aenc_chns[id] : nullptr;
  case RK_ID_RGA:
    mutex = &g_rga_mtx;
    return id < RGA_MAX_CHN_NUM ? &g_rga_chns[id] : nullptr;
  case RK_ID_ADEC:
    mutex = &g_adec_mtx;
    return id < ADEC_MAX_CHN_NUM ? &g_adec_chns[id] : nullptr;
  case RK_ID_VDEC:
    mutex = &g_vdec_mtx;
    return id < VDEC_MAX_CHN_NUM ? &g_vdec_chns[id] : nullptr;
  case RK_ID_VMIX:
    if (id >= VMIX_MAX_DEV_NUM)
      return nullptr;
    mutex = &g_vmix_dev[id].VmMtx;
    return &g_vmix_dev[id].VmChns[0];
  default:
    return nullptr;
  }
}

RK_S32 RK_MPI_SYS_SetMediaBufferDepth(MOD_ID_E module, RK_S32 id, RK_S32 depth) {
  std::mutex *mutex;
  auto *channel = BufferChannel(module, id, mutex);
  if (!channel || depth < 0)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(*mutex);
  if (channel->status < CHN_STATUS_OPEN)
    return -RK_ERR_SYS_NOT_PERM;
  channel->buffer_depth = depth;
  return RK_ERR_SYS_OK;
}

static RK_S32 StartReading(MOD_ID_E module, RK_S32 id,
                           RkmediaChannel *&channel, uint64_t &epoch) {
  std::mutex *mutex;
  channel = BufferChannel(module, id, mutex);
  if (!channel)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(*mutex);
  if (channel->status < CHN_STATUS_OPEN || !channel->rkmedia_flow)
    return -RK_ERR_SYS_NOT_PERM;
  epoch = RkmediaChnInitBuffer(channel);
  if (channel->rkmedia_out_cb_status == CHN_OUT_CB_CLOSE ||
      (module == RK_ID_VMIX && channel->rkmedia_out_cb_status == CHN_OUT_CB_INIT))
    channel->rkmedia_flow->SetOutputCallBack(channel, FlowOutputCallback);
  channel->rkmedia_out_cb_status = CHN_OUT_CB_USER;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_SYS_StartGetMediaBuffer(MOD_ID_E module, RK_S32 id) {
  RkmediaChannel *channel;
  uint64_t epoch;
  return StartReading(module, id, channel, epoch);
}

RK_S32 RK_MPI_SYS_StopGetMediaBuffer(MOD_ID_E module, RK_S32 id) {
  std::mutex *mutex;
  auto *channel = BufferChannel(module, id, mutex);
  if (!channel)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(*mutex);
  if (channel->status < CHN_STATUS_OPEN || !channel->rkmedia_flow)
    return -RK_ERR_SYS_NOT_PERM;
  bool keep_luma = false;
  if (module == RK_ID_VI) {
    std::lock_guard<std::mutex> luma(channel->luma_buf_mtx);
    keep_luma = channel->luma_buf_start;
  }
  channel->rkmedia_out_cb_status = keep_luma ? CHN_OUT_CB_LUMA : CHN_OUT_CB_CLOSE;
  if (!keep_luma)
    channel->rkmedia_flow->SetOutputCallBack(nullptr, nullptr);
  RkmediaChnClearBuffer(channel);
  return RK_ERR_SYS_OK;
}

MEDIA_BUFFER RK_MPI_SYS_GetMediaBuffer(MOD_ID_E module, RK_S32 id,
                                       RK_S32 timeout) {
  RkmediaChannel *channel;
  uint64_t epoch;
  if (StartReading(module, id, channel, epoch))
    return nullptr;
  return RkmediaChnPopBuffer(channel, timeout, epoch);
}

RK_S32 RK_MPI_SYS_SendMediaBuffer(MOD_ID_E enModID, RK_S32 s32ChnID,
                                  MEDIA_BUFFER buffer) {
  if (!buffer)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  RkmediaChannel *target_chn = NULL;
  std::mutex *target_mutex = NULL;

  switch (enModID) {
  case RK_ID_VENC:
    if (s32ChnID < 0 || s32ChnID >= VENC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_venc_chns[s32ChnID];
    target_mutex = &g_venc_mtx;
    break;
  case RK_ID_AENC:
    if (s32ChnID < 0 || s32ChnID >= AENC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_aenc_chns[s32ChnID];
    target_mutex = &g_aenc_mtx;
    break;
  case RK_ID_ALGO_MD:
    if (s32ChnID < 0 || s32ChnID >= ALGO_MD_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_algo_md_chns[s32ChnID];
    target_mutex = &g_algo_md_mtx;
    break;
  case RK_ID_ALGO_OD:
    if (s32ChnID < 0 || s32ChnID >= ALGO_OD_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_algo_od_chns[s32ChnID];
    target_mutex = &g_algo_od_mtx;
    break;
  case RK_ID_ADEC:
    if (s32ChnID < 0 || s32ChnID >= ADEC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_adec_chns[s32ChnID];
    target_mutex = &g_adec_mtx;
    break;
  case RK_ID_AO:
    if (s32ChnID < 0 || s32ChnID >= AO_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_ao_chns[s32ChnID];
    target_mutex = &g_ao_mtx;
    break;
  case RK_ID_RGA:
    if (s32ChnID < 0 || s32ChnID >= RGA_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_rga_chns[s32ChnID];
    target_mutex = &g_rga_mtx;
    break;
  case RK_ID_VO:
    if (s32ChnID < 0 || s32ChnID >= VO_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vo_chns[s32ChnID];
    target_mutex = &g_vo_mtx;
    break;
  case RK_ID_VP:
    if (s32ChnID < 0 || s32ChnID >= VP_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vp_chns[s32ChnID];
    target_mutex = &g_vp_mtx;
    break;
  case RK_ID_VDEC:
    if (s32ChnID < 0 || s32ChnID >= VDEC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vdec_chns[s32ChnID];
    target_mutex = &g_vdec_mtx;
    break;
  default:
    return -RK_ERR_SYS_NOT_SUPPORT;
  }

  MEDIA_BUFFER_IMPLE *mb = (MEDIA_BUFFER_IMPLE *)buffer;
  if (enModID == RK_ID_RGA) {
    if (OutputCallbackScope::Contains(target_chn))
      return -RK_ERR_RGA_BUSY;
    std::unique_lock<std::mutex> guard(*target_mutex);
    if (target_chn->status < CHN_STATUS_OPEN || !target_chn->rkmedia_flow)
      return -RK_ERR_SYS_NOT_PERM;
    struct ActiveSend {
      RkmediaChannel &channel;
      std::unique_lock<std::mutex> &guard;
      ~ActiveSend() {
        guard.lock();
        if (!--channel.active_sends)
          channel.sends_done.notify_all();
      }
    } active{*target_chn, guard};
    auto flow = target_chn->rkmedia_flow;
    ++target_chn->active_sends;
    guard.unlock();
    flow->SendInput(mb->rkmedia_mb, 0);
    return RK_ERR_SYS_OK;
  }
  target_mutex->lock();
  if (target_chn->rkmedia_flow) {
    target_chn->rkmedia_flow->SendInput(mb->rkmedia_mb, 0);
  } else {
    target_mutex->unlock();
    return -RK_ERR_SYS_NOT_PERM;
  }

  target_mutex->unlock();
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_SYS_DevSendMediaBuffer(MOD_ID_E enModID, RK_S32 s32DevId,
                                     RK_S32 s32ChnID, MEDIA_BUFFER buffer) {
  if (!buffer)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  RkmediaChannel *target_chn = NULL;
  std::mutex *target_mutex = NULL;
  int target_slot = 0;

  switch (enModID) {
  case RK_ID_VMIX:
    if (s32ChnID < 0 || s32ChnID >= VMIX_MAX_CHN_NUM || s32DevId < 0 ||
        s32DevId >= VMIX_MAX_DEV_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vmix_dev[s32DevId].VmChns[s32ChnID];
    target_mutex = &g_vmix_dev[s32DevId].VmMtx;
    target_slot = s32ChnID;
    break;
  default:
    return RK_MPI_SYS_SendMediaBuffer(enModID, s32ChnID, buffer);
  }

  MEDIA_BUFFER_IMPLE *mb = (MEDIA_BUFFER_IMPLE *)buffer;
  target_mutex->lock();
  if (target_chn->rkmedia_flow) {
    target_chn->rkmedia_flow->SendInput(mb->rkmedia_mb, target_slot);
  } else {
    target_mutex->unlock();
    return -RK_ERR_SYS_NOT_PERM;
  }

  target_mutex->unlock();
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_SYS_SetFrameRate(MOD_ID_E enModID, RK_S32 s32ChnID,
                               MPP_FPS_ATTR_S *pstFpsAttr) {
  RkmediaChannel *target_chn = NULL;
  std::mutex *target_mutex = NULL;

  if (!pstFpsAttr || pstFpsAttr->s32FpsInDen <= 0 || pstFpsAttr->s32FpsOutDen <= 0)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  const int64_t s32FpsInRatio =
      static_cast<int64_t>(pstFpsAttr->s32FpsInNum) * pstFpsAttr->s32FpsOutDen;
  const int64_t s32FpsOutRatio =
      static_cast<int64_t>(pstFpsAttr->s32FpsOutNum) * pstFpsAttr->s32FpsInDen;

  if (s32FpsInRatio < s32FpsOutRatio || s32FpsInRatio > INT32_MAX ||
      s32FpsOutRatio < INT32_MIN)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  switch (enModID) {
  case RK_ID_VI:
    if (s32ChnID < 0 || s32ChnID >= VI_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vi_chns[s32ChnID];
    target_mutex = &g_vi_mtx;
    break;
  case RK_ID_VENC:
    if (s32ChnID < 0 || s32ChnID >= VENC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_venc_chns[s32ChnID];
    target_mutex = &g_venc_mtx;
    break;
  case RK_ID_AENC:
    if (s32ChnID < 0 || s32ChnID >= AENC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_aenc_chns[s32ChnID];
    target_mutex = &g_aenc_mtx;
    break;
  case RK_ID_ALGO_MD:
    if (s32ChnID < 0 || s32ChnID >= ALGO_MD_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_algo_md_chns[s32ChnID];
    target_mutex = &g_algo_md_mtx;
    break;
  case RK_ID_ALGO_OD:
    if (s32ChnID < 0 || s32ChnID >= ALGO_OD_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_algo_od_chns[s32ChnID];
    target_mutex = &g_algo_od_mtx;
    break;
  case RK_ID_ADEC:
    if (s32ChnID < 0 || s32ChnID >= ADEC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_adec_chns[s32ChnID];
    target_mutex = &g_adec_mtx;
    break;
  case RK_ID_AO:
    if (s32ChnID < 0 || s32ChnID >= AO_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_ao_chns[s32ChnID];
    target_mutex = &g_ao_mtx;
    break;
  case RK_ID_RGA:
    if (s32ChnID < 0 || s32ChnID >= RGA_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_rga_chns[s32ChnID];
    target_mutex = &g_rga_mtx;
    break;
  case RK_ID_VO:
    if (s32ChnID < 0 || s32ChnID >= VO_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vo_chns[s32ChnID];
    target_mutex = &g_vo_mtx;
    break;
  case RK_ID_VDEC:
    if (s32ChnID < 0 || s32ChnID >= VDEC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vdec_chns[s32ChnID];
    target_mutex = &g_vdec_mtx;
    break;
  default:
    return -RK_ERR_SYS_NOT_SUPPORT;
  }

  target_mutex->lock();
  if (target_chn->status < CHN_STATUS_OPEN) {
    RKMEDIA_LOGE("%s Mode[%s]:Chn[%d] in status[%d], "
                 "this operation is not allowed!\n",
                 __func__, ModIdToString(enModID), s32ChnID,
                 target_chn->status.load());
    target_mutex->unlock();
    return -RK_ERR_SYS_NOT_PERM;
  }

  RK_S32 ret = 0;
  ret = target_chn->rkmedia_flow->SetInputFpsControl(s32FpsInRatio,
                                                     s32FpsOutRatio);
  target_mutex->unlock();
  if (ret)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_SYS_StartRecvFrame(MOD_ID_E enModID, RK_S32 s32ChnID,
                                 const MPP_RECV_PIC_PARAM_S *pstRecvParam) {
  RkmediaChannel *target_chn = NULL;
  std::mutex *target_mutex = NULL;

  if (!pstRecvParam)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  switch (enModID) {
  case RK_ID_VENC:
    if (s32ChnID < 0 || s32ChnID >= VENC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_venc_chns[s32ChnID];
    target_mutex = &g_venc_mtx;
    break;
  case RK_ID_AENC:
    if (s32ChnID < 0 || s32ChnID >= AENC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_aenc_chns[s32ChnID];
    target_mutex = &g_aenc_mtx;
    break;
  case RK_ID_ALGO_MD:
    if (s32ChnID < 0 || s32ChnID >= ALGO_MD_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_algo_md_chns[s32ChnID];
    target_mutex = &g_algo_md_mtx;
    break;
  case RK_ID_ALGO_OD:
    if (s32ChnID < 0 || s32ChnID >= ALGO_OD_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_algo_od_chns[s32ChnID];
    target_mutex = &g_algo_od_mtx;
    break;
  case RK_ID_ADEC:
    if (s32ChnID < 0 || s32ChnID >= ADEC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_adec_chns[s32ChnID];
    target_mutex = &g_adec_mtx;
    break;
  case RK_ID_AO:
    if (s32ChnID < 0 || s32ChnID >= AO_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_ao_chns[s32ChnID];
    target_mutex = &g_ao_mtx;
    break;
  case RK_ID_RGA:
    if (s32ChnID < 0 || s32ChnID >= RGA_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_rga_chns[s32ChnID];
    target_mutex = &g_rga_mtx;
    break;
  case RK_ID_VO:
    if (s32ChnID < 0 || s32ChnID >= VO_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vo_chns[s32ChnID];
    target_mutex = &g_vo_mtx;
    break;
  case RK_ID_VDEC:
    if (s32ChnID < 0 || s32ChnID >= VDEC_MAX_CHN_NUM)
      return -RK_ERR_SYS_ILLEGAL_PARAM;
    target_chn = &g_vdec_chns[s32ChnID];
    target_mutex = &g_vdec_mtx;
    break;
  default:
    return -RK_ERR_SYS_NOT_SUPPORT;
  }

  target_mutex->lock();
  if (target_chn->status < CHN_STATUS_OPEN) {
    RKMEDIA_LOGE("%s Mode[%s]:Chn[%d] in status[%d], "
                 "this operation is not allowed!\n",
                 __func__, ModIdToString(enModID), s32ChnID,
                 target_chn->status.load());
    target_mutex->unlock();
    return -RK_ERR_SYS_NOT_PERM;
  }
  int ret;
  ret = target_chn->rkmedia_flow->SetRunTimes(pstRecvParam->s32RecvPicNum);
  target_mutex->unlock();
  if (ret != pstRecvParam->s32RecvPicNum)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_LOG_SetLevelConf(LOG_LEVEL_CONF_S *pstConf) {
  if (!pstConf || pstConf->s32Level < SHRT_MIN || pstConf->s32Level > SHRT_MAX)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  if (!strncmp(pstConf->cModName, "all", sizeof(pstConf->cModName))) {
    for (int i = 0; i < RK_ID_BUTT; i++) {
      __atomic_store_n(&g_level_list[i], pstConf->s32Level, __ATOMIC_RELAXED);
    }
    return RK_ERR_SYS_OK;
  }

  if ((pstConf->enModId < 0) || (pstConf->enModId >= RK_ID_BUTT))
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  __atomic_store_n(&g_level_list[pstConf->enModId], pstConf->s32Level,
                   __ATOMIC_RELAXED);

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_LOG_GetLevelConf(LOG_LEVEL_CONF_S *pstConf) {
  if (!pstConf)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  if ((pstConf->enModId < 0) || (pstConf->enModId >= RK_ID_BUTT))
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  pstConf->s32Level =
      __atomic_load_n(&g_level_list[pstConf->enModId], __ATOMIC_RELAXED);
  snprintf(pstConf->cModName, sizeof(pstConf->cModName), "%s",
           ModIdToString(pstConf->enModId));
  return RK_ERR_SYS_OK;
}

/********************************************************************
 * Vi api
 ********************************************************************/
RK_S32 RK_MPI_VI_SetChnAttr(VI_PIPE ViPipe, VI_CHN ViChn,
                            const VI_CHN_ATTR_S *pstChnAttr) {
  if ((ViPipe < 0) || (ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_VI_INVALID_CHNID;

  if (!pstChnAttr || !pstChnAttr->pcVideoNode || !*pstChnAttr->pcVideoNode ||
      !pstChnAttr->u32Width || !pstChnAttr->u32Height ||
      pstChnAttr->u32Width > INT_MAX || pstChnAttr->u32Height > INT_MAX ||
      pstChnAttr->u32BufCnt < 2 || pstChnAttr->u32BufCnt > INT_MAX ||
      ImageTypeToString(pstChnAttr->enPixFmt).empty())
    return -RK_ERR_VI_ILLEGAL_PARAM;

  std::lock_guard<std::mutex> guard(g_vi_mtx);
  auto &ch = g_vi_chns[ViChn];
  if (ch.status != CHN_STATUS_CLOSED)
    return -RK_ERR_VI_BUSY;
  ch.device_node = pstChnAttr->pcVideoNode;
  ch.vi_attr.attr = *pstChnAttr;
  ch.vi_attr.attr.pcVideoNode = ch.device_node.c_str();
  ch.status = CHN_STATUS_READY;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_GetChnAttr(VI_PIPE ViPipe, VI_CHN ViChn,
                            VI_CHN_ATTR_S *pstChnAttr) {
  if ((ViPipe < 0) || (ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_VI_INVALID_CHNID;

  if (!pstChnAttr) {
    return -RK_ERR_SYS_NULL_PTR;
  }

  RK_S32 ret = RK_ERR_SYS_OK;
  g_vi_mtx.lock();
  do {
    if (g_vi_chns[ViChn].status == CHN_STATUS_CLOSED) {
      ret = -RK_ERR_SYS_NOTREADY;
      break;
    }
    memcpy(pstChnAttr, &g_vi_chns[ViChn].vi_attr.attr, sizeof(VI_CHN_ATTR_S));
  } while (0);
  g_vi_mtx.unlock();

  return ret;
}

RK_S32 RK_MPI_VI_EnableChn(VI_PIPE ViPipe, VI_CHN ViChn) {
  if ((ViPipe < 0) || (ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_VI_INVALID_CHNID;

  g_vi_mtx.lock();
  if (g_vi_chns[ViChn].status != CHN_STATUS_READY) {
    g_vi_mtx.unlock();
    return (g_vi_chns[ViChn].status > CHN_STATUS_READY) ? -RK_ERR_VI_EXIST
                                                        : -RK_ERR_VI_NOT_CONFIG;
  }

  RKMEDIA_LOGI("%s: Enable VI[%d:%d]:%s, %dx%d Start...\n", __func__, ViPipe,
               ViChn, g_vi_chns[ViChn].vi_attr.attr.pcVideoNode,
               g_vi_chns[ViChn].vi_attr.attr.u32Width,
               g_vi_chns[ViChn].vi_attr.attr.u32Height);

  // For debug VI
  RK_U8 u8DbgFlag = 0;
  FILE *DbgFile = fopen(VI_DEBUG_PATH, "r");
  if (DbgFile) {
    RK_CHAR chrValue = 0;
    if (fread(&chrValue, 1, 1, DbgFile) != 1) {
      chrValue = 0;
    }
    if ((chrValue == 'y') || (chrValue == 'Y')) {
      RKMEDIA_LOGI("VI[%d:%d] enable debug mode(with ispp reg info)\n", ViPipe,
                   ViChn);
      u8DbgFlag = 1;
    }
    fclose(DbgFile);
  }

  // Reading yuv from camera
  std::string flow_name = "source_stream";
  std::string flow_param;
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "v4l2_capture_stream");
  std::string stream_param;
  PARAM_STRING_APPEND_TO(stream_param, KEY_CAMERA_ID, ViPipe);
  PARAM_STRING_APPEND(stream_param, KEY_DEVICE,
                      g_vi_chns[ViChn].vi_attr.attr.pcVideoNode);
  PARAM_STRING_APPEND(stream_param, KEY_V4L2_CAP_TYPE,
                      KEY_V4L2_C_TYPE(VIDEO_CAPTURE));
  if (u8DbgFlag) {
    PARAM_STRING_APPEND_TO(stream_param, KEY_USE_LIBV4L2, 0);
    PARAM_STRING_APPEND(stream_param, KEY_V4L2_MEM_TYPE,
                        KEY_V4L2_M_TYPE(MEMORY_MMAP));
  } else {
#ifdef HAVE_LIBV4L2
    PARAM_STRING_APPEND_TO(stream_param, KEY_USE_LIBV4L2, 1);
#endif
    if (g_vi_chns[ViChn].vi_attr.attr.enBufType == VI_CHN_BUF_TYPE_MMAP) {
      PARAM_STRING_APPEND(stream_param, KEY_V4L2_MEM_TYPE,
                          KEY_V4L2_M_TYPE(MEMORY_MMAP));
    } else {
      PARAM_STRING_APPEND(stream_param, KEY_V4L2_MEM_TYPE,
                          KEY_V4L2_M_TYPE(MEMORY_DMABUF));
    }
  }

  PARAM_STRING_APPEND_TO(stream_param, KEY_FRAMES,
                         g_vi_chns[ViChn].vi_attr.attr.u32BufCnt);
  PARAM_STRING_APPEND(
      stream_param, KEY_OUTPUTDATATYPE,
      ImageTypeToString(g_vi_chns[ViChn].vi_attr.attr.enPixFmt));
  PARAM_STRING_APPEND_TO(stream_param, KEY_BUFFER_WIDTH,
                         g_vi_chns[ViChn].vi_attr.attr.u32Width);
  PARAM_STRING_APPEND_TO(stream_param, KEY_BUFFER_HEIGHT,
                         g_vi_chns[ViChn].vi_attr.attr.u32Height);
  flow_param = easymedia::JoinFlowParam(flow_param, 1, stream_param);
  RKMEDIA_LOGD("#VI: v4l2 source flow param:\n%s\n", flow_param.c_str());
  RK_S8 s8RetryCnt = 3;
  while (s8RetryCnt > 0) {
    g_vi_chns[ViChn].rkmedia_flow = easymedia::REFLECTOR(
        Flow)::Create<easymedia::Flow>(flow_name.c_str(), flow_param.c_str());
    if (g_vi_chns[ViChn].rkmedia_flow)
      break; // Stop while
    RKMEDIA_LOGW(
        "VI[%d]:\"%s\" buffer may be occupied by other modules or apps, "
        "try again...\n",
        ViChn, g_vi_chns[ViChn].vi_attr.attr.pcVideoNode);
    s8RetryCnt--;
    msleep(50);
  }

  if (!g_vi_chns[ViChn].rkmedia_flow) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_BUSY;
  }

  g_vi_chns[ViChn].luma_buf_mtx.lock();
  g_vi_chns[ViChn].luma_buf_quit = false;
  g_vi_chns[ViChn].luma_buf_start = false;
  g_vi_chns[ViChn].luma_buf_mtx.unlock();

  g_vi_chns[ViChn].rkmedia_out_cb_status = CHN_OUT_CB_INIT;
  g_vi_chns[ViChn].buffer_depth = 2;
  RkmediaChnInitBuffer(&g_vi_chns[ViChn]);
  g_vi_chns[ViChn].rkmedia_flow->SetOutputCallBack(&g_vi_chns[ViChn],
                                                   FlowOutputCallback);
  g_vi_chns[ViChn].status = CHN_STATUS_OPEN;

  RKMEDIA_LOGI("%s: Enable VI[%d:%d]:%s, %dx%d End...\n", __func__, ViPipe,
               ViChn, g_vi_chns[ViChn].vi_attr.attr.pcVideoNode,
               g_vi_chns[ViChn].vi_attr.attr.u32Width,
               g_vi_chns[ViChn].vi_attr.attr.u32Height);

  g_vi_mtx.unlock();
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_DisableChn(VI_PIPE ViPipe, VI_CHN ViChn) {
  if ((ViPipe < 0) || (ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  auto &channel = g_vi_chns[ViChn];
  if (OutputCallbackScope::Contains(&channel))
    return -RK_ERR_VI_BUSY;
  std::unique_lock<std::mutex> guard(g_vi_mtx);
  if (channel.status == CHN_STATUS_CLOSED)
    return RK_ERR_SYS_OK;
  if (channel.status == CHN_STATUS_BIND || channel.status == CHN_STATUS_STOPPING)
    return -RK_ERR_SYS_NOT_PERM;
  channel.status = CHN_STATUS_STOPPING;
  auto flow = std::move(channel.rkmedia_flow);
  {
    std::lock_guard<std::mutex> lock(channel.luma_buf_mtx);
    channel.luma_rkmedia_buf.reset();
    channel.luma_buf_quit = true;
    channel.luma_buf_start = false;
    ++channel.luma_epoch;
    channel.luma_buf_cond.notify_all();
  }
  guard.unlock();
  if (flow)
    flow->SetOutputCallBack(nullptr, nullptr);
  RkmediaChnClearBuffer(&channel);
  flow.reset();
  guard.lock();
  channel.out_cb = nullptr;
  channel.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}

static RK_U64
rkmediaCalculateRegionLuma(std::shared_ptr<easymedia::ImageBuffer> &rkmedia_mb,
                           const RECT_S *ptrRect) {
  RK_U64 sum = 0;
  ImageInfo &imgInfo = rkmedia_mb->GetImageInfo();

  if ((imgInfo.pix_fmt != PIX_FMT_YUV420P) &&
      (imgInfo.pix_fmt != PIX_FMT_NV12) && (imgInfo.pix_fmt != PIX_FMT_NV21) &&
      (imgInfo.pix_fmt != PIX_FMT_YUV422P) &&
      (imgInfo.pix_fmt != PIX_FMT_NV16) && (imgInfo.pix_fmt != PIX_FMT_NV61)) {
    RKMEDIA_LOGE("%s not support image type!\n", __func__);
    return 0;
  }

  if (ptrRect->s32X < 0 || ptrRect->s32Y < 0 ||
      static_cast<int64_t>(ptrRect->s32X) + ptrRect->u32Width > imgInfo.width ||
      static_cast<int64_t>(ptrRect->s32Y) + ptrRect->u32Height > imgInfo.height) {
    RKMEDIA_LOGE("%s rect[%d,%d,%u,%u] out of image wxh[%d, %d]\n", __func__,
                 ptrRect->s32X, ptrRect->s32Y, ptrRect->u32Width,
                 ptrRect->u32Height, imgInfo.width, imgInfo.height);
    return 0;
  }

  const size_t line_size = imgInfo.vir_width;
  RK_U8 *rect_start =
      (RK_U8 *)rkmedia_mb->GetPtr() + ptrRect->s32Y * line_size + ptrRect->s32X;
  for (RK_U32 i = 0; i < ptrRect->u32Height; i++) {
    RK_U8 *line_start = rect_start + i * line_size;
    for (RK_U32 j = 0; j < ptrRect->u32Width; j++) {
      sum += *(line_start + j);
    }
  }

  return sum;
}

// Caller holds both g_vi_mtx and luma_buf_mtx, in that order.
static void StartViLuma(RkmediaChannel &ch) {
  ch.luma_buf_start = true;
  if (ch.rkmedia_out_cb_status == CHN_OUT_CB_CLOSE) {
    ch.rkmedia_out_cb_status = CHN_OUT_CB_LUMA;
    ch.rkmedia_flow->SetOutputCallBack(&ch, FlowOutputCallback);
  }
}

RK_S32 RK_MPI_VI_StartRegionLuma(VI_CHN id) {
  if (id < 0 || id >= VI_MAX_CHN_NUM)
    return -RK_ERR_VI_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_vi_mtx);
  auto &ch = g_vi_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_VI_NOTREADY;
  std::lock_guard<std::mutex> lock(ch.luma_buf_mtx);
  StartViLuma(ch);
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_StopRegionLuma(VI_CHN id) {
  if (id < 0 || id >= VI_MAX_CHN_NUM)
    return -RK_ERR_VI_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_vi_mtx);
  auto &ch = g_vi_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_VI_NOTREADY;
  std::lock_guard<std::mutex> lock(ch.luma_buf_mtx);
  ch.luma_buf_start = false;
  ch.luma_rkmedia_buf.reset();
  ++ch.luma_epoch;
  ch.luma_buf_cond.notify_all();
  if (ch.rkmedia_out_cb_status == CHN_OUT_CB_LUMA) {
    ch.rkmedia_out_cb_status = CHN_OUT_CB_CLOSE;
    ch.rkmedia_flow->SetOutputCallBack(nullptr, nullptr);
  }
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_GetChnRegionLuma(VI_PIPE pipe, VI_CHN id,
                                  const VIDEO_REGION_INFO_S *regions,
                                  RK_U64 *sums, RK_S32 ms) {
  if (pipe < 0 || id < 0 || id >= VI_MAX_CHN_NUM)
    return -RK_ERR_VI_INVALID_CHNID;
  if (!regions || !regions->pstRegion || !regions->u32RegionNum || !sums)
    return -RK_ERR_VI_ILLEGAL_PARAM;

  auto &ch = g_vi_chns[id];
  std::unique_lock<std::mutex> guard(g_vi_mtx);
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_VI_NOTREADY;
  const auto &attr = ch.vi_attr.attr;
  for (RK_U32 i = 0; i < regions->u32RegionNum; ++i) {
    const auto &r = regions->pstRegion[i];
    if (r.s32X < 0 || r.s32Y < 0 || !r.u32Width || !r.u32Height ||
        uint64_t(r.s32X) + r.u32Width > attr.u32Width ||
        uint64_t(r.s32Y) + r.u32Height > attr.u32Height)
      return -RK_ERR_VI_ILLEGAL_PARAM;
  }

  std::unique_lock<std::mutex> lock(ch.luma_buf_mtx);
  StartViLuma(ch);
  const uint64_t epoch = ch.luma_epoch;
  guard.unlock();
  auto done = [&] { return epoch != ch.luma_epoch || ch.luma_rkmedia_buf; };
  if (ms < 0)
    ch.luma_buf_cond.wait(lock, done);
  else if (ms > 0 && !ch.luma_buf_cond.wait_for(lock, std::chrono::milliseconds(ms), done))
    return -RK_ERR_VI_TIMEOUT;
  if (epoch != ch.luma_epoch || !ch.luma_rkmedia_buf)
    return -RK_ERR_VI_BUF_EMPTY;
  auto image = std::static_pointer_cast<ImageBuffer>(ch.luma_rkmedia_buf);
  ch.luma_rkmedia_buf.reset();
  lock.unlock();
  const auto &info = image->GetImageInfo();
  if (!image->GetPtr() || info.width <= 0 || info.height <= 0 ||
      info.vir_width < info.width || info.vir_height < info.height ||
      size_t(info.vir_width) > image->GetSize() / info.height ||
      size_t(info.vir_width) > image->GetValidSize() / info.height)
    return -RK_ERR_VI_BUF_EMPTY;
  image->BeginCPUAccess(true);
  for (RK_U32 i = 0; i < regions->u32RegionNum; ++i)
    sums[i] = rkmediaCalculateRegionLuma(image, &regions->pstRegion[i]);
  image->EndCPUAccess(true);
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_StartStream(VI_PIPE ViPipe, VI_CHN ViChn) {
  if ((ViPipe < 0) || (ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_VI_INVALID_CHNID;

  g_vi_mtx.lock();
  if (g_vi_chns[ViChn].status < CHN_STATUS_OPEN) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_BUSY;
  }

  if (!g_vi_chns[ViChn].rkmedia_flow) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_NOTREADY;
  }

  g_vi_chns[ViChn].rkmedia_flow->StartStream();
  g_vi_mtx.unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_SetUserPic(VI_CHN ViChn, VI_USERPIC_ATTR_S *pstUsrPicAttr) {
  if ((ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_VI_INVALID_CHNID;

  if (!pstUsrPicAttr || !pstUsrPicAttr->pvPicPtr ||
      !pstUsrPicAttr->u32Width || !pstUsrPicAttr->u32Height ||
      pstUsrPicAttr->u32Width > INT_MAX || pstUsrPicAttr->u32Height > INT_MAX)
    return -RK_ERR_VI_ILLEGAL_PARAM;

  g_vi_mtx.lock();
  if (g_vi_chns[ViChn].status < CHN_STATUS_OPEN) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_BUSY;
  }

  if (!g_vi_chns[ViChn].rkmedia_flow) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_NOTREADY;
  }

  PixelFormat src_pixfmt =
      StringToPixFmt(ImageTypeToString(pstUsrPicAttr->enPixFmt).c_str());

  PixelFormat trg_pixfmt = StringToPixFmt(
      ImageTypeToString(g_vi_chns[ViChn].vi_attr.attr.enPixFmt).c_str());
  RK_U32 u32PicSize =
      CalPixFmtSize(trg_pixfmt, g_vi_chns[ViChn].vi_attr.attr.u32Width,
                    g_vi_chns[ViChn].vi_attr.attr.u32Height);
  if (src_pixfmt == PIX_FMT_NONE || trg_pixfmt == PIX_FMT_NONE ||
      !CalPixFmtSize(src_pixfmt, pstUsrPicAttr->u32Width, pstUsrPicAttr->u32Height) ||
      u32PicSize == 0) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_ILLEGAL_PARAM;
  }

  // Resize/convert through RGA when available. A core build without RGA still
  // supports an already matching user picture and rejects conversion clearly.
  RK_VOID *pvPicPtr = malloc(u32PicSize);
  if (pvPicPtr == NULL) {
    g_vi_mtx.unlock();
    return -RK_ERR_SYS_NOMEM;
  }
  const auto &target = g_vi_chns[ViChn].vi_attr.attr;
  if (src_pixfmt == trg_pixfmt && pstUsrPicAttr->u32Width == target.u32Width &&
      pstUsrPicAttr->u32Height == target.u32Height) {
    memcpy(pvPicPtr, pstUsrPicAttr->pvPicPtr, u32PicSize);
  } else {
#ifdef RKMEDIA_RKRGA_ENABLED
    const int src_rga_format = get_rga_format(src_pixfmt);
    const int dst_rga_format = get_rga_format(trg_pixfmt);
    if (src_rga_format < 0 || dst_rga_format < 0) {
      free(pvPicPtr);
      g_vi_mtx.unlock();
      return -RK_ERR_SYS_NOT_SUPPORT;
    }

    rga_buffer_t src_info = wrapbuffer_virtualaddr(
        pstUsrPicAttr->pvPicPtr, pstUsrPicAttr->u32Width,
        pstUsrPicAttr->u32Height, src_rga_format);
    rga_buffer_t dst_info = wrapbuffer_virtualaddr(
        pvPicPtr, g_vi_chns[ViChn].vi_attr.attr.u32Width,
        g_vi_chns[ViChn].vi_attr.attr.u32Height, dst_rga_format);
    const IM_STATUS resize_status = imresize(src_info, dst_info);
    if (resize_status != IM_STATUS_SUCCESS) {
      RKMEDIA_LOGE("VI user picture RGA resize failed: status=%d (%s)\n",
                   resize_status, imStrError(resize_status));
      free(pvPicPtr);
      g_vi_mtx.unlock();
      return -RK_ERR_SYS_NOT_SUPPORT;
    }
#else
    free(pvPicPtr);
    g_vi_mtx.unlock();
    return -RK_ERR_SYS_NOT_SUPPORT;
#endif
  }

  UserPicArg rkmedia_user_pic_arg = {};
  rkmedia_user_pic_arg.size = u32PicSize;
  rkmedia_user_pic_arg.data = pvPicPtr;
  int ret = g_vi_chns[ViChn].rkmedia_flow->Control(
      easymedia::S_INSERT_USER_PICTURE, &rkmedia_user_pic_arg);
  free(pvPicPtr);
  g_vi_mtx.unlock();

  return ret ? -RK_ERR_VI_ILLEGAL_PARAM : RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_EnableUserPic(VI_CHN ViChn) {
  if ((ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_VI_INVALID_CHNID;

  g_vi_mtx.lock();
  if (g_vi_chns[ViChn].status < CHN_STATUS_OPEN) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_BUSY;
  }

  if (!g_vi_chns[ViChn].rkmedia_flow) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_NOTREADY;
  }

  int ret =
      g_vi_chns[ViChn].rkmedia_flow->Control(easymedia::S_ENABLE_USER_PICTURE);
  g_vi_mtx.unlock();

  return ret ? -RK_ERR_VI_NOTREADY : RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_DisableUserPic(VI_CHN ViChn) {
  if ((ViChn < 0) || (ViChn >= VI_MAX_CHN_NUM))
    return -RK_ERR_VI_INVALID_CHNID;

  g_vi_mtx.lock();
  if (g_vi_chns[ViChn].status < CHN_STATUS_OPEN) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_BUSY;
  }

  if (!g_vi_chns[ViChn].rkmedia_flow) {
    g_vi_mtx.unlock();
    return -RK_ERR_VI_NOTREADY;
  }

  int ret =
      g_vi_chns[ViChn].rkmedia_flow->Control(easymedia::S_DISABLE_USER_PICTURE);
  g_vi_mtx.unlock();

  return ret ? -RK_ERR_VI_ILLEGAL_PARAM : RK_ERR_SYS_OK;
}

static bool ValidViRegion(const VI_CHN_ATTR_S &attr, const OSD_REGION_INFO_S &r) {
  return static_cast<unsigned>(r.enRegionId) < OSD_REGIONS_CNT &&
         (!r.u8Enable || (r.u32Width && r.u32Height &&
          uint64_t(r.u32PosX) + r.u32Width <= attr.u32Width &&
          uint64_t(r.u32PosY) + r.u32Height <= attr.u32Height));
}

RK_S32 RK_MPI_VI_RGN_SetCover(VI_PIPE pipe, VI_CHN id,
                              const OSD_REGION_INFO_S *region,
                              const COVER_INFO_S *cover) {
  if (pipe < 0 || id < 0 || id >= VI_MAX_CHN_NUM)
    return -RK_ERR_VI_INVALID_CHNID;
  if (!region)
    return -RK_ERR_VI_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_vi_mtx);
  auto &ch = g_vi_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_VI_BUSY;
  if (!ValidViRegion(ch.vi_attr.attr, *region))
    return -RK_ERR_VI_ILLEGAL_PARAM;
  ImageBorder line = {};
  line.id = region->enRegionId;
  line.enable = region->u8Enable;
  if (line.enable) {
    if (!cover || cover->enPixelFormat != PIXEL_FORMAT_ARGB_8888)
      return -RK_ERR_VI_ILLEGAL_PARAM;
    line.x = region->u32PosX;
    line.y = region->u32PosY;
    line.w = region->u32Width;
    line.h = region->u32Height;
    line.color = cover->u32Color;
  }
  return ch.rkmedia_flow->Control(S_RGA_LINE_INFO, &line)
             ? -RK_ERR_VI_ILLEGAL_PARAM : RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VI_RGN_SetBitMap(VI_PIPE pipe, VI_CHN id,
                               const OSD_REGION_INFO_S *region,
                               const BITMAP_S *bitmap) {
  if (pipe < 0 || id < 0 || id >= VI_MAX_CHN_NUM)
    return -RK_ERR_VI_INVALID_CHNID;
  if (!region)
    return -RK_ERR_VI_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_vi_mtx);
  auto &ch = g_vi_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_VI_BUSY;
  if (!ValidViRegion(ch.vi_attr.attr, *region))
    return -RK_ERR_VI_ILLEGAL_PARAM;
  ImageOsd osd = {};
  osd.id = region->enRegionId;
  osd.enable = region->u8Enable;
  if (osd.enable) {
    if (!bitmap || !bitmap->pData || bitmap->enPixelFormat != PIXEL_FORMAT_ARGB_8888 ||
        bitmap->u32Width != region->u32Width || bitmap->u32Height != region->u32Height)
      return -RK_ERR_VI_ILLEGAL_PARAM;
    osd.x = region->u32PosX;
    osd.y = region->u32PosY;
    osd.w = region->u32Width;
    osd.h = region->u32Height;
    osd.data = bitmap->pData;
    osd.pix_fmt = PIX_FMT_ARGB8888;
  }
  return ch.rkmedia_flow->Control(S_RGA_OSD_INFO, &osd)
             ? -RK_ERR_VI_ILLEGAL_PARAM : RK_ERR_SYS_OK;
}

/********************************************************************
 * Venc api
 ********************************************************************/
static RK_S32 RkmediaCreateJpegSnapPipeline(RkmediaChannel *VenChn) {
  std::shared_ptr<easymedia::Flow> video_encoder_flow;
  std::shared_ptr<easymedia::Flow> video_decoder_flow;
  std::shared_ptr<easymedia::Flow> video_jpeg_flow;
  std::shared_ptr<easymedia::Flow> video_rga_flow;
  RK_BOOL bEnableRga = RK_FALSE;
  RK_U32 u32InFpsNum = 1;
  RK_U32 u32InFpsDen = 1;
  RK_U32 u32OutFpsNum = 1;
  RK_U32 u32OutFpsDen = 1;
  RK_S32 s32ZoomWidth = 0;
  RK_S32 s32ZoomHeight = 0;
  RK_S32 s32ZoomVirWidth = 0;
  RK_S32 s32ZoomVirHeight = 0;
  const RK_CHAR *pcRkmediaRcMode = nullptr;
  const RK_CHAR *pcRkmediaCodecType = nullptr;
  VENC_CHN_ATTR_S *stVencChnAttr = &VenChn->venc_attr.attr;
  VENC_CHN_PARAM_S *stVencChnParam = &VenChn->venc_attr.param;
  VENC_ROTATION_E enRotation = stVencChnAttr->stVencAttr.enRotation;
  // pre encoder bps, in FIXQP mode, bps is invalid.
  RK_S32 pre_enc_bps = 2000000;
  RK_S32 mjpeg_bps = 0;
  RK_S32 video_width = stVencChnAttr->stVencAttr.u32PicWidth;
  RK_S32 video_height = stVencChnAttr->stVencAttr.u32PicHeight;
  RK_S32 vir_width = stVencChnAttr->stVencAttr.u32VirWidth;
  RK_S32 vir_height = stVencChnAttr->stVencAttr.u32VirHeight;
  std::string pixel_format =
      ImageTypeToString(stVencChnAttr->stVencAttr.imageType);

  if (stVencChnAttr->stVencAttr.enType == RK_CODEC_TYPE_MJPEG) {
    // MJPEG:
    if (stVencChnAttr->stRcAttr.enRcMode == VENC_RC_MODE_MJPEGCBR) {
      mjpeg_bps = stVencChnAttr->stRcAttr.stMjpegCbr.u32BitRate;
      u32InFpsNum = stVencChnAttr->stRcAttr.stMjpegCbr.u32SrcFrameRateNum;
      u32InFpsDen = stVencChnAttr->stRcAttr.stMjpegCbr.u32SrcFrameRateDen;
      u32OutFpsNum = stVencChnAttr->stRcAttr.stMjpegCbr.fr32DstFrameRateNum;
      u32OutFpsDen = stVencChnAttr->stRcAttr.stMjpegCbr.fr32DstFrameRateDen;
      pcRkmediaRcMode = KEY_CBR;
    } else if (stVencChnAttr->stRcAttr.enRcMode == VENC_RC_MODE_MJPEGVBR) {
      mjpeg_bps = stVencChnAttr->stRcAttr.stMjpegVbr.u32BitRate;
      u32InFpsNum = stVencChnAttr->stRcAttr.stMjpegVbr.u32SrcFrameRateNum;
      u32InFpsDen = stVencChnAttr->stRcAttr.stMjpegVbr.u32SrcFrameRateDen;
      u32OutFpsNum = stVencChnAttr->stRcAttr.stMjpegVbr.fr32DstFrameRateNum;
      u32OutFpsDen = stVencChnAttr->stRcAttr.stMjpegVbr.fr32DstFrameRateDen;
      pcRkmediaRcMode = KEY_VBR;
    } else {
      RKMEDIA_LOGE("[%s]: Invalid RcMode[%d]\n", __func__,
                   stVencChnAttr->stRcAttr.enRcMode);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }

    if ((mjpeg_bps < 2000) || (mjpeg_bps > 100000000)) {
      RKMEDIA_LOGE("[%s]: Invalid BitRate[%d], should be [2000, 100000000]\n",
                   __func__, mjpeg_bps);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }
    if (!u32InFpsNum) {
      RKMEDIA_LOGE("[%s]: Invalid src frame rate [%d/%d]\n", __func__,
                   u32InFpsNum, u32InFpsDen);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }
    if (!u32OutFpsNum) {
      RKMEDIA_LOGE("[%s]: Invalid dst frame rate [%d/%d]\n", __func__,
                   u32OutFpsNum, u32OutFpsDen);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }
    pcRkmediaCodecType = VIDEO_MJPEG;
    // Scaling parameter analysis
    s32ZoomWidth = stVencChnAttr->stVencAttr.stAttrMjpege.u32ZoomWidth;
    s32ZoomHeight = stVencChnAttr->stVencAttr.stAttrMjpege.u32ZoomHeight;
    s32ZoomVirWidth = stVencChnAttr->stVencAttr.stAttrMjpege.u32ZoomVirWidth;
    s32ZoomVirHeight = stVencChnAttr->stVencAttr.stAttrMjpege.u32ZoomVirHeight;
  } else {
    // JPEG
    pcRkmediaCodecType = IMAGE_JPEG;
    // Scaling parameter analysis
    s32ZoomWidth = stVencChnAttr->stVencAttr.stAttrJpege.u32ZoomWidth;
    s32ZoomHeight = stVencChnAttr->stVencAttr.stAttrJpege.u32ZoomHeight;
    s32ZoomVirWidth = stVencChnAttr->stVencAttr.stAttrJpege.u32ZoomVirWidth;
    s32ZoomVirHeight = stVencChnAttr->stVencAttr.stAttrJpege.u32ZoomVirHeight;
  }

  std::string flow_name = "video_enc";
  std::string flow_param = "";
  std::string enc_param = "";
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkmpp");
  PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE, pixel_format);
  PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE, VIDEO_H265);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_WIDTH, video_width);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_HEIGHT, video_height);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_WIDTH, vir_width);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_HEIGHT, vir_height);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_X, 0);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_Y, 0);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_W, video_width);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_H, video_height);
  PARAM_STRING_APPEND_TO(enc_param, KEY_COMPRESS_BITRATE, pre_enc_bps);
  PARAM_STRING_APPEND_TO(enc_param, KEY_COMPRESS_BITRATE_MAX, pre_enc_bps);
  PARAM_STRING_APPEND_TO(enc_param, KEY_COMPRESS_BITRATE_MIN, pre_enc_bps);
  PARAM_STRING_APPEND(enc_param, KEY_VIDEO_GOP, "1");
  // set input fps
  std::string str_fps_in;
  str_fps_in.append(std::to_string(u32InFpsNum))
      .append("/")
      .append(std::to_string(u32InFpsDen));
  PARAM_STRING_APPEND(enc_param, KEY_FPS_IN, str_fps_in);
  // set output fps
  std::string str_fps_out;
  str_fps_out.append(std::to_string(u32OutFpsNum))
      .append("/")
      .append(std::to_string(u32OutFpsDen));
  PARAM_STRING_APPEND(enc_param, KEY_FPS, str_fps_out);
  // jpeg pre encoder work in fixqp mode
  PARAM_STRING_APPEND(enc_param, KEY_COMPRESS_RC_MODE, KEY_FIXQP);
  PARAM_STRING_APPEND(enc_param, KEY_COMPRESS_QP_INIT, "15");
  PARAM_STRING_APPEND_TO(enc_param, KEY_ROTATION, enRotation);

  flow_param = easymedia::JoinFlowParam(flow_param, 1, enc_param);
  RKMEDIA_LOGD("#JPEG: Pre encoder flow param:\n%s\n", flow_param.c_str());
  video_encoder_flow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      flow_name.c_str(), flow_param.c_str());
  if (!video_encoder_flow) {
    RKMEDIA_LOGE("[%s]: Create flow %s failed\n", __func__, flow_name.c_str());
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }

  flow_name = "video_dec";
  flow_param = "";
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkmpp");
  PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE, VIDEO_H265);
  PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE, IMAGE_NV12);
  std::string dec_param = "";
  PARAM_STRING_APPEND(dec_param, KEY_INPUTDATATYPE, VIDEO_H265);
  PARAM_STRING_APPEND_TO(dec_param, KEY_MPP_SPLIT_MODE, 0);
  PARAM_STRING_APPEND_TO(dec_param, KEY_OUTPUT_TIMEOUT, -1);

  flow_param = easymedia::JoinFlowParam(flow_param, 1, dec_param);
  RKMEDIA_LOGD("#JPEG: Pre decoder flow param:\n%s\n", flow_param.c_str());
  video_decoder_flow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      flow_name.c_str(), flow_param.c_str());
  if (!video_decoder_flow) {
    RKMEDIA_LOGE("[%s]: Create flow %s failed\n", __func__, flow_name.c_str());
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }

  RK_S32 jpeg_width = video_width;
  RK_S32 jpeg_height = video_height;
  RK_S32 s32RgaWidth = s32ZoomWidth;
  RK_S32 s32RgaHeight = s32ZoomHeight;
  RK_S32 s32RgaVirWidht = UPALIGNTO16(s32ZoomVirWidth);
  RK_S32 s32RgaVirHeight = UPALIGNTO16(s32ZoomVirHeight);
  if ((enRotation == VENC_ROTATION_90) || (enRotation == VENC_ROTATION_270)) {
    jpeg_width = video_height;
    jpeg_height = video_width;
    s32RgaWidth = s32ZoomHeight;
    s32RgaHeight = s32ZoomWidth;
    s32RgaVirWidht = UPALIGNTO16(s32ZoomVirHeight);
    s32RgaVirHeight = UPALIGNTO16(s32ZoomVirWidth);
  }

  RK_S32 jpeg_vir_height = UPALIGNTO(jpeg_height, 8);
  // The virtual width of the image output by the hevc decoder
  // is an odd multiple of 256.
  RK_S32 jpeg_vir_width = UPALIGNTO(jpeg_width, 256);
  if (((jpeg_vir_width / 256) % 2) == 0)
    jpeg_vir_width += 256;

  // When the zoom parameter is valid and is not equal to
  // the original resolution, the zoom function will be turned on.
  if ((s32RgaWidth > 0) && (s32RgaHeight > 0) && (s32RgaVirWidht > 0) &&
      (s32RgaVirHeight > 0) &&
      ((s32RgaWidth != video_width) || (s32RgaHeight != video_height) ||
       (s32RgaVirWidht != vir_width) || (s32RgaVirHeight != vir_height))) {
    flow_name = "filter";
    flow_param = "";
    PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkrga");
    PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE, IMAGE_NV12);
    // Set output buffer type.
    PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE, IMAGE_NV12);
    // Set output buffer size.
    PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_WIDTH, s32RgaWidth);
    PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_HEIGHT, s32RgaHeight);
    PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_VIR_WIDTH, s32RgaVirWidht);
    PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_VIR_HEIGHT, s32RgaVirHeight);
    // enable buffer pool
    PARAM_STRING_APPEND(flow_param, KEY_MEM_TYPE, KEY_MEM_HARDWARE);
    PARAM_STRING_APPEND_TO(flow_param, KEY_MEM_CNT, 2);

    std::string filter_param = "";
    ImageRect src_rect = {0, 0, jpeg_width, jpeg_height};
    ImageRect dst_rect = {0, 0, s32RgaWidth, s32RgaHeight};
    std::vector<ImageRect> rect_vect;
    rect_vect.push_back(src_rect);
    rect_vect.push_back(dst_rect);
    PARAM_STRING_APPEND(filter_param, KEY_BUFFER_RECT,
                        easymedia::TwoImageRectToString(rect_vect).c_str());
    PARAM_STRING_APPEND_TO(filter_param, KEY_BUFFER_ROTATE, 0);
    flow_param = easymedia::JoinFlowParam(flow_param, 1, filter_param);
    RKMEDIA_LOGD("#JPEG: Pre process flow param:\n%s\n", flow_param.c_str());
    video_rga_flow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
        flow_name.c_str(), flow_param.c_str());
    if (!video_rga_flow) {
      RKMEDIA_LOGE("[%s]: Create flow filter:rga failed\n", __func__);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }
    // enable rga process.
    bEnableRga = RK_TRUE;
    jpeg_width = s32RgaWidth;
    jpeg_height = s32RgaHeight;
    jpeg_vir_width = s32RgaVirWidht;
    jpeg_vir_height = s32RgaVirHeight;
  }

  flow_name = "video_enc";
  flow_param = "";
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkmpp");
  PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE, IMAGE_NV12);
  PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE, pcRkmediaCodecType);
  enc_param = "";
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_WIDTH, jpeg_width);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_HEIGHT, jpeg_height);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_WIDTH, jpeg_vir_width);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_HEIGHT, jpeg_vir_height);
  if (stVencChnParam->stCropCfg.bEnable) {
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_X,
                           stVencChnParam->stCropCfg.stRect.s32X);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_Y,
                           stVencChnParam->stCropCfg.stRect.s32Y);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_W,
                           stVencChnParam->stCropCfg.stRect.u32Width);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_H,
                           stVencChnParam->stCropCfg.stRect.u32Height);
  } else {
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_X, 0);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_Y, 0);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_W, jpeg_width);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_H, jpeg_height);
  }

  if (stVencChnAttr->stVencAttr.enType == RK_CODEC_TYPE_MJPEG) {
    // MJPEG
    PARAM_STRING_APPEND_TO(enc_param, KEY_COMPRESS_BITRATE_MAX, mjpeg_bps);
    PARAM_STRING_APPEND(enc_param, KEY_FPS, str_fps_out);
    PARAM_STRING_APPEND(enc_param, KEY_FPS_IN, str_fps_out);
    PARAM_STRING_APPEND(enc_param, KEY_COMPRESS_RC_MODE, pcRkmediaRcMode);
  } else {
    // JPEG
    PARAM_STRING_APPEND_TO(enc_param, KEY_JPEG_QFACTOR, 50);
  }

  flow_param = easymedia::JoinFlowParam(flow_param, 1, enc_param);
  RKMEDIA_LOGD("#JPEG: [%s] encoder flow param:\n%s\n", pcRkmediaCodecType,
               flow_param.c_str());
  video_jpeg_flow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      flow_name.c_str(), flow_param.c_str());
  if (!video_jpeg_flow) {
    RKMEDIA_LOGE("[%s]: Create flow %s failed\n", __func__, flow_name.c_str());
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }

#if DEBUG_JPEG_SAVE_H265
  std::shared_ptr<easymedia::Flow> video_save_flow;
  flow_name = "file_write_flow";
  flow_param = "";
  PARAM_STRING_APPEND(flow_param, KEY_PATH, "/tmp/jpeg.h265");
  PARAM_STRING_APPEND(flow_param, KEY_OPEN_MODE, "w+");
  printf("\n#FileWrite:\n%s\n", flow_param.c_str());
  video_save_flow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      flow_name.c_str(), flow_param.c_str());
  if (!video_save_flow) {
    fprintf(stderr, "Create flow %s failed\n", flow_name.c_str());
    exit(EXIT_FAILURE);
  }
  video_encoder_flow->AddDownFlow(video_save_flow, 0, 0);
#endif // DEBUG_JPEG_SAVE_H265

  video_encoder_flow->SetFlowTag("JpegPreEncoder");
  video_decoder_flow->SetFlowTag("JpegPreDecoder");
  video_jpeg_flow->SetFlowTag("JpegEncoder");
  if (bEnableRga)
    video_rga_flow->SetFlowTag("JpegRgaFilter");

  // rkmedia flow bind.
  if (bEnableRga) {
    video_rga_flow->AddDownFlow(video_jpeg_flow, 0, 0);
    video_decoder_flow->AddDownFlow(video_rga_flow, 0, 0);
  } else {
    video_decoder_flow->AddDownFlow(video_jpeg_flow, 0, 0);
  }
  video_encoder_flow->AddDownFlow(video_decoder_flow, 0, 0);
  // Init buffer list.
  RkmediaChnInitBuffer(VenChn);
  video_jpeg_flow->SetOutputCallBack(VenChn, FlowOutputCallback);

  VenChn->rkmedia_flow = video_jpeg_flow;
  VenChn->rkmedia_flow_list.push_back(video_decoder_flow);
  if (bEnableRga)
    VenChn->rkmedia_flow_list.push_back(video_rga_flow);
  VenChn->rkmedia_flow_list.push_back(video_jpeg_flow);
  if (pipe2(VenChn->wake_fd, O_CLOEXEC | O_NONBLOCK) == -1) {
    VenChn->wake_fd[0] = -1;
    VenChn->wake_fd[1] = -1;
    RKMEDIA_LOGW("Create pipe failed!\n");
  }
  VenChn->status = CHN_STATUS_OPEN;

  VenChn->venc_attr.bFullFunc = RK_TRUE;
  return RK_ERR_SYS_OK;
}

static RK_S32 RkmediaCreateJpegLight(RkmediaChannel *VenChn) {
  VENC_CHN_ATTR_S *stVencChnAttr = &VenChn->venc_attr.attr;
  VENC_CHN_PARAM_S *stVencChnParam = &VenChn->venc_attr.param;
  if ((stVencChnAttr->stVencAttr.enType != RK_CODEC_TYPE_JPEG) &&
      (stVencChnAttr->stVencAttr.enType != RK_CODEC_TYPE_MJPEG))
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  std::shared_ptr<easymedia::Flow> video_jpeg_flow;
  RK_U32 u32InFpsNum = 1;
  RK_U32 u32InFpsDen = 1;
  RK_U32 u32OutFpsNum = 1;
  RK_U32 u32OutFpsDen = 1;
  const RK_CHAR *pcRkmediaRcMode = nullptr;
  const RK_CHAR *pcRkmediaCodecType = nullptr;
  RK_S32 mjpeg_bps = 0;
  RK_S32 video_width = stVencChnAttr->stVencAttr.u32PicWidth;
  RK_S32 video_height = stVencChnAttr->stVencAttr.u32PicHeight;
  RK_S32 vir_width = stVencChnAttr->stVencAttr.u32VirWidth;
  RK_S32 vir_height = stVencChnAttr->stVencAttr.u32VirHeight;
  std::string pixel_format =
      ImageTypeToString(stVencChnAttr->stVencAttr.imageType);
  VENC_ROTATION_E enRotation = stVencChnAttr->stVencAttr.enRotation;

  if (stVencChnAttr->stVencAttr.enType == RK_CODEC_TYPE_MJPEG) {
    // MJPEG:
    if (stVencChnAttr->stRcAttr.enRcMode == VENC_RC_MODE_MJPEGCBR) {
      mjpeg_bps = stVencChnAttr->stRcAttr.stMjpegCbr.u32BitRate;
      u32InFpsNum = stVencChnAttr->stRcAttr.stMjpegCbr.u32SrcFrameRateNum;
      u32InFpsDen = stVencChnAttr->stRcAttr.stMjpegCbr.u32SrcFrameRateDen;
      u32OutFpsNum = stVencChnAttr->stRcAttr.stMjpegCbr.fr32DstFrameRateNum;
      u32OutFpsDen = stVencChnAttr->stRcAttr.stMjpegCbr.fr32DstFrameRateDen;
      pcRkmediaRcMode = KEY_CBR;
    } else if (stVencChnAttr->stRcAttr.enRcMode == VENC_RC_MODE_MJPEGVBR) {
      mjpeg_bps = stVencChnAttr->stRcAttr.stMjpegVbr.u32BitRate;
      u32InFpsNum = stVencChnAttr->stRcAttr.stMjpegVbr.u32SrcFrameRateNum;
      u32InFpsDen = stVencChnAttr->stRcAttr.stMjpegVbr.u32SrcFrameRateDen;
      u32OutFpsNum = stVencChnAttr->stRcAttr.stMjpegVbr.fr32DstFrameRateNum;
      u32OutFpsDen = stVencChnAttr->stRcAttr.stMjpegVbr.fr32DstFrameRateDen;
      pcRkmediaRcMode = KEY_VBR;
    } else {
      RKMEDIA_LOGE("[%s]: Invalid RcMode[%d]\n", __func__,
                   stVencChnAttr->stRcAttr.enRcMode);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }

    if ((mjpeg_bps < 2000) || (mjpeg_bps > 100000000)) {
      RKMEDIA_LOGE("[%s]: Invalid BitRate[%d], should be [2000, 100000000]\n",
                   __func__, mjpeg_bps);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }
    if (!u32InFpsNum) {
      RKMEDIA_LOGE("[%s]: Invalid src frame rate [%d/%d]\n", __func__,
                   u32InFpsNum, u32InFpsDen);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }
    if (!u32OutFpsNum) {
      RKMEDIA_LOGE("[%s]: Invalid dst frame rate [%d/%d]\n", __func__,
                   u32OutFpsNum, u32OutFpsDen);
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    }
    pcRkmediaCodecType = VIDEO_MJPEG;
  } else {
    // JPEG
    pcRkmediaCodecType = IMAGE_JPEG;
  }

  std::string flow_name = "video_enc";
  std::string flow_param = "";
  std::string enc_param = "";
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkmpp");
  PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE, pixel_format);
  PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE, pcRkmediaCodecType);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_WIDTH, video_width);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_HEIGHT, video_height);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_WIDTH, vir_width);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_HEIGHT, vir_height);
  PARAM_STRING_APPEND_TO(enc_param, KEY_ROTATION, enRotation);
  if (stVencChnParam->stCropCfg.bEnable) {
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_X,
                           stVencChnParam->stCropCfg.stRect.s32X);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_Y,
                           stVencChnParam->stCropCfg.stRect.s32Y);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_W,
                           stVencChnParam->stCropCfg.stRect.u32Width);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_H,
                           stVencChnParam->stCropCfg.stRect.u32Height);
  } else {
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_X, 0);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_Y, 0);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_W, video_width);
    PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_H, video_height);
  }

  if (stVencChnAttr->stVencAttr.enType == RK_CODEC_TYPE_MJPEG) {
    // MJPEG
    // set input fps
    std::string str_fps_in;
    str_fps_in.append(std::to_string(u32InFpsNum))
        .append("/")
        .append(std::to_string(u32InFpsDen));
    PARAM_STRING_APPEND(enc_param, KEY_FPS_IN, str_fps_in);
    // set output fps
    std::string str_fps_out;
    str_fps_out.append(std::to_string(u32OutFpsNum))
        .append("/")
        .append(std::to_string(u32OutFpsDen));
    PARAM_STRING_APPEND(enc_param, KEY_FPS, str_fps_out);
    PARAM_STRING_APPEND_TO(enc_param, KEY_COMPRESS_BITRATE_MAX, mjpeg_bps);
    PARAM_STRING_APPEND(enc_param, KEY_COMPRESS_RC_MODE, pcRkmediaRcMode);
  } else {
    // JPEG
    PARAM_STRING_APPEND_TO(enc_param, KEY_JPEG_QFACTOR, 50);
  }

  flow_param = easymedia::JoinFlowParam(flow_param, 1, enc_param);
  RKMEDIA_LOGD("#JPEG-LT: [%s] encoder flow param:\n%s\n", pcRkmediaCodecType,
               flow_param.c_str());
  video_jpeg_flow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      flow_name.c_str(), flow_param.c_str());
  if (!video_jpeg_flow) {
    RKMEDIA_LOGE("[%s]: Create flow %s failed\n", __func__, flow_name.c_str());
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }

  video_jpeg_flow->SetFlowTag("JpegLightEncoder");
  // Init buffer list.
  RkmediaChnInitBuffer(VenChn);
  video_jpeg_flow->SetOutputCallBack(VenChn, FlowOutputCallback);

  VenChn->rkmedia_flow = video_jpeg_flow;
  VenChn->rkmedia_flow_list.push_back(video_jpeg_flow);
  if (pipe2(VenChn->wake_fd, O_CLOEXEC | O_NONBLOCK) == -1) {
    VenChn->wake_fd[0] = -1;
    VenChn->wake_fd[1] = -1;
    RKMEDIA_LOGW("Create pipe failed!\n");
  }
  VenChn->status = CHN_STATUS_OPEN;

  VenChn->venc_attr.bFullFunc = RK_FALSE;
  return RK_ERR_SYS_OK;
}

// Read and write the active union member explicitly. In particular, MJPEG
// has no GOP field and variable-rate video stores a ceiling, not a target.
struct VencRates {
  RK_U32 in_num, in_den, out_num, out_den, gop, bitrate;

  template <typename T>
  static VencRates From(const T &r, RK_U32 gop, RK_U32 bitrate) {
    return {r.u32SrcFrameRateNum,
            r.u32SrcFrameRateDen,
            r.fr32DstFrameRateNum,
            r.fr32DstFrameRateDen,
            gop,
            bitrate};
  }

  static VencRates Read(const VENC_RC_ATTR_S &rc) {
    switch (rc.enRcMode) {
    case VENC_RC_MODE_H264CBR:
      return From(rc.stH264Cbr, rc.stH264Cbr.u32Gop, rc.stH264Cbr.u32BitRate);
    case VENC_RC_MODE_H264VBR:
      return From(rc.stH264Vbr, rc.stH264Vbr.u32Gop,
                  rc.stH264Vbr.u32MaxBitRate);
    case VENC_RC_MODE_H264AVBR:
      return From(rc.stH264Avbr, rc.stH264Avbr.u32Gop,
                  rc.stH264Avbr.u32MaxBitRate);
    case VENC_RC_MODE_H265CBR:
      return From(rc.stH265Cbr, rc.stH265Cbr.u32Gop, rc.stH265Cbr.u32BitRate);
    case VENC_RC_MODE_H265VBR:
      return From(rc.stH265Vbr, rc.stH265Vbr.u32Gop,
                  rc.stH265Vbr.u32MaxBitRate);
    case VENC_RC_MODE_H265AVBR:
      return From(rc.stH265Avbr, rc.stH265Avbr.u32Gop,
                  rc.stH265Avbr.u32MaxBitRate);
    case VENC_RC_MODE_MJPEGCBR:
      return From(rc.stMjpegCbr, 0, rc.stMjpegCbr.u32BitRate);
    case VENC_RC_MODE_MJPEGVBR:
      return From(rc.stMjpegVbr, 0, rc.stMjpegVbr.u32BitRate);
    default:
      return {};
    }
  }

  void Store(VENC_RC_ATTR_S &rc) const {
    switch (rc.enRcMode) {
    case VENC_RC_MODE_H264CBR:
      rc.stH264Cbr = {gop, in_num, in_den, out_num, out_den, bitrate};
      break;
    case VENC_RC_MODE_H264VBR:
      rc.stH264Vbr = {gop, in_num, in_den, out_num, out_den, bitrate};
      break;
    case VENC_RC_MODE_H264AVBR:
      rc.stH264Avbr = {gop, in_num, in_den, out_num, out_den, bitrate};
      break;
    case VENC_RC_MODE_H265CBR:
      rc.stH265Cbr = {gop, in_num, in_den, out_num, out_den, bitrate};
      break;
    case VENC_RC_MODE_H265VBR:
      rc.stH265Vbr = {gop, in_num, in_den, out_num, out_den, bitrate};
      break;
    case VENC_RC_MODE_H265AVBR:
      rc.stH265Avbr = {gop, in_num, in_den, out_num, out_den, bitrate};
      break;
    case VENC_RC_MODE_MJPEGCBR:
      rc.stMjpegCbr = {in_num, in_den, out_num, out_den, bitrate};
      break;
    case VENC_RC_MODE_MJPEGVBR:
      rc.stMjpegVbr = {in_num, in_den, out_num, out_den, bitrate};
      break;
    default:
      break;
    }
  }

  bool SameFps(const VencRates &other) const {
    return in_num == other.in_num && in_den == other.in_den &&
           out_num == other.out_num && out_den == other.out_den;
  }
};

static const char *VencRateMode(VENC_RC_MODE_E mode) {
  switch (mode) {
  case VENC_RC_MODE_H264CBR:
  case VENC_RC_MODE_H265CBR:
  case VENC_RC_MODE_MJPEGCBR:
    return KEY_CBR;
  case VENC_RC_MODE_H264VBR:
  case VENC_RC_MODE_H265VBR:
  case VENC_RC_MODE_MJPEGVBR:
    return KEY_VBR;
  case VENC_RC_MODE_H264AVBR:
  case VENC_RC_MODE_H265AVBR:
    return KEY_AVBR;
  default:
    return nullptr;
  }
}

static bool VencUsesMaxRate(VENC_RC_MODE_E mode) {
  return mode == VENC_RC_MODE_H264VBR || mode == VENC_RC_MODE_H264AVBR ||
         mode == VENC_RC_MODE_H265VBR || mode == VENC_RC_MODE_H265AVBR;
}

static bool ValidVencSize(RK_U32 width, RK_U32 height, RK_U32 stride,
                          RK_U32 rows) {
  return width && height && width <= stride && height <= rows &&
         stride <= INT_MAX && rows <= INT_MAX;
}

static bool ValidVencRotation(VENC_ROTATION_E rotation) {
  return rotation == VENC_ROTATION_0 || rotation == VENC_ROTATION_90 ||
         rotation == VENC_ROTATION_180 || rotation == VENC_ROTATION_270;
}

static bool ValidVencMode(CODEC_TYPE_E codec, VENC_RC_MODE_E mode) {
  switch (codec) {
  case RK_CODEC_TYPE_H264:
    return mode >= VENC_RC_MODE_H264CBR && mode <= VENC_RC_MODE_H264AVBR;
  case RK_CODEC_TYPE_H265:
    return mode >= VENC_RC_MODE_H265CBR && mode <= VENC_RC_MODE_H265AVBR;
  case RK_CODEC_TYPE_MJPEG:
    return mode == VENC_RC_MODE_MJPEGCBR || mode == VENC_RC_MODE_MJPEGVBR;
  default:
    return false;
  }
}

static RK_S32 SetRcModeLocked(RkmediaChannel &channel, VENC_RC_MODE_E RcMode) {
  if (!ValidVencMode(channel.venc_attr.attr.stVencAttr.enType, RcMode))
    return -RK_ERR_VENC_NOT_SUPPORT;
  auto &rc = channel.venc_attr.attr.stRcAttr;
  const auto rates = VencRates::Read(rc);
  if (video_encoder_set_rc_mode(channel.rkmedia_flow, VencRateMode(RcMode)))
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  rc.enRcMode = RcMode;
  rates.Store(rc);
  return RK_ERR_SYS_OK;
}

static RK_S32 SetBitrateLocked(RkmediaChannel &channel, RK_U32 u32BitRate,
                               RK_U32 u32MinBitRate, RK_U32 u32MaxBitRate) {
  if (channel.venc_attr.attr.stVencAttr.enType == RK_CODEC_TYPE_JPEG)
    return -RK_ERR_VENC_NOT_SUPPORT;
  auto &flow = channel.rkmedia_flow_list.empty()
                   ? channel.rkmedia_flow
                   : channel.rkmedia_flow_list.back();
  int ret =
      video_encoder_set_bps(flow, u32BitRate, u32MinBitRate, u32MaxBitRate);
  if (!ret) {
    auto &rc = channel.venc_attr.attr.stRcAttr;
    auto rates = VencRates::Read(rc);
    rates.bitrate = VencUsesMaxRate(rc.enRcMode) ? u32MaxBitRate : u32BitRate;
    rates.Store(rc);
  }
  return ret;
}

static RK_S32 SetFpsLocked(RkmediaChannel &channel, RK_U8 u8OutNum,
                           RK_U8 u8OutDen, RK_U8 u8InNum, RK_U8 u8InDen) {
  if (channel.venc_attr.attr.stVencAttr.enType == RK_CODEC_TYPE_JPEG)
    return -RK_ERR_VENC_NOT_SUPPORT;
  auto &flow = channel.rkmedia_flow_list.empty()
                   ? channel.rkmedia_flow
                   : channel.rkmedia_flow_list.back();
  int ret = video_encoder_set_fps(flow, u8OutNum, u8OutDen, u8InNum, u8InDen);
  if (!ret) {
    auto &rc = channel.venc_attr.attr.stRcAttr;
    auto rates = VencRates::Read(rc);
    if (u8InNum) {
      rates.in_num = u8InNum;
      rates.in_den = u8InDen;
    }
    rates.out_num = u8OutNum;
    rates.out_den = u8OutDen;
    rates.Store(rc);
  }
  return ret;
}

static RK_S32 SetGopLocked(RkmediaChannel &channel, RK_U32 u32Gop) {
  if (!u32Gop || u32Gop > 65536)
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  auto &attr = channel.venc_attr.attr;
  if (attr.stVencAttr.enType != RK_CODEC_TYPE_H264 &&
      attr.stVencAttr.enType != RK_CODEC_TYPE_H265)
    return -RK_ERR_VENC_NOT_SUPPORT;
  int ret = video_encoder_set_gop_size(channel.rkmedia_flow, u32Gop);
  if (!ret) {
    attr.stGopAttr.u32GopSize = u32Gop;
    auto rates = VencRates::Read(attr.stRcAttr);
    rates.gop = u32Gop;
    rates.Store(attr.stRcAttr);
  }
  return ret;
}

static RK_S32 SetAvcProfileLocked(RkmediaChannel &channel, RK_U32 u32Profile,
                                  RK_U32 u32Level) {
  if (channel.venc_attr.attr.stVencAttr.enType != RK_CODEC_TYPE_H264)
    return -RK_ERR_VENC_NOT_SUPPORT;
  int ret =
      video_encoder_set_avc_profile(channel.rkmedia_flow, u32Profile, u32Level);
  if (!ret) {
    channel.venc_attr.attr.stVencAttr.u32Profile = u32Profile;
    channel.venc_attr.attr.stVencAttr.stAttrH264e.u32Level = u32Level;
  }
  return ret;
}

static RK_S32 SetResolutionLocked(RkmediaChannel &channel,
                                  VENC_RESOLUTION_PARAM_S stResolutionParam) {
  if (channel.venc_attr.bFullFunc) {
    return -RK_ERR_VENC_NOT_SUPPORT;
  }

  if (!ValidVencSize(stResolutionParam.u32Width, stResolutionParam.u32Height,
                     stResolutionParam.u32VirWidth,
                     stResolutionParam.u32VirHeight))
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  VideoResolutionCfg vid_cfg = {};
  vid_cfg.width = stResolutionParam.u32Width;
  vid_cfg.height = stResolutionParam.u32Height;
  vid_cfg.vir_width = stResolutionParam.u32VirWidth;
  vid_cfg.vir_height = stResolutionParam.u32VirHeight;
  vid_cfg.x = 0;
  vid_cfg.y = 0;
  vid_cfg.w = vid_cfg.width;
  vid_cfg.h = vid_cfg.height;

  int ret = video_encoder_set_resolution(channel.rkmedia_flow, &vid_cfg);
  if (!ret) {
    channel.venc_attr.attr.stVencAttr.u32VirWidth =
        stResolutionParam.u32VirWidth;
    channel.venc_attr.attr.stVencAttr.u32VirHeight =
        stResolutionParam.u32VirHeight;
    channel.venc_attr.attr.stVencAttr.u32PicWidth = stResolutionParam.u32Width;
    channel.venc_attr.attr.stVencAttr.u32PicHeight =
        stResolutionParam.u32Height;
    channel.venc_attr.param.stCropCfg.bEnable = RK_FALSE;
  }
  return ret;
}

static RK_S32 SetRotationLocked(RkmediaChannel &channel,
                                VENC_ROTATION_E rotation_rate) {
  if (channel.venc_attr.bFullFunc) {
    return -RK_ERR_VENC_NOT_SUPPORT;
  }
  if ((channel.venc_attr.attr.stVencAttr.enType == RK_CODEC_TYPE_JPEG) ||
      (channel.venc_attr.attr.stVencAttr.enType == RK_CODEC_TYPE_MJPEG)) {
    return -RK_ERR_VENC_NOT_SUPPORT;
  }
  if (!ValidVencRotation(rotation_rate))
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  int ret = video_encoder_set_rotation(channel.rkmedia_flow, rotation_rate);
  if (!ret) {
    channel.venc_attr.attr.stVencAttr.enRotation = rotation_rate;
  }
  return ret;
}

static RK_S32 SetGopModeLocked(RkmediaChannel &channel,
                               const VENC_GOP_ATTR_S *pstGopModeAttr) {
  EncGopModeParam rkmedia_param;
  memset(&rkmedia_param, 0, sizeof(rkmedia_param));
  switch (pstGopModeAttr->enGopMode) {
  case VENC_GOPMODE_NORMALP:
    rkmedia_param.mode = GOP_MODE_NORMALP;
    rkmedia_param.ip_qp_delta = pstGopModeAttr->s32IPQpDelta;
    break;
  case VENC_GOPMODE_TSVC:
    rkmedia_param.mode = GOP_MODE_TSVC3;
    break;
  case VENC_GOPMODE_SMARTP:
    rkmedia_param.mode = GOP_MODE_SMARTP;
    rkmedia_param.ip_qp_delta = pstGopModeAttr->s32IPQpDelta;
    rkmedia_param.interval = pstGopModeAttr->u32BgInterval;
    rkmedia_param.gop_size = pstGopModeAttr->u32GopSize;
    rkmedia_param.vi_qp_delta = pstGopModeAttr->s32ViQpDelta;
    break;
  default:
    RKMEDIA_LOGE("invalid gop mode(%d)!\n", pstGopModeAttr->enGopMode);
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }

  int ret = easymedia::video_encoder_set_gop_mode(channel.rkmedia_flow,
                                                  &rkmedia_param);
  if (!ret) {
    channel.venc_attr.attr.stGopAttr = *pstGopModeAttr;
  }
  return ret;
}

// The channel mutex protects all attributes, including the control cache.
static RK_S32 InitVencAttributes(RkmediaChannel &channel,
                                 const VENC_CHN_ATTR_S &attr) {
  if (channel.status != CHN_STATUS_CLOSED)
    return -RK_ERR_VENC_EXIST;
  const auto &v = attr.stVencAttr;
  if (!ValidVencSize(v.u32PicWidth, v.u32PicHeight, v.u32VirWidth,
                     v.u32VirHeight) ||
      (v.enType != RK_CODEC_TYPE_JPEG &&
       !ValidVencMode(v.enType, attr.stRcAttr.enRcMode)))
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  channel.out_cb = nullptr;
  channel.rkmedia_out_cb_status = CHN_OUT_CB_INIT;
  channel.buffer_depth = 2;
  channel.bColorTblInit = RK_FALSE;
  channel.bColorDichotomyEnable = RK_FALSE;
  channel.venc_attr = {};
  channel.venc_attr.attr = attr;
  channel.venc_attr.super_frame.enRcPriority = VENC_RC_PRIORITY_BITRATE_FIRST;
  if (!ValidVencRotation(v.enRotation))
    channel.venc_attr.attr.stVencAttr.enRotation = VENC_ROTATION_0;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_CreateChn(VENC_CHN VeChn, VENC_CHN_ATTR_S *stVencChnAttr) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;

  if (!stVencChnAttr)
    return -RK_ERR_VENC_NULL_PTR;

  std::lock_guard<std::mutex> guard(g_venc_mtx);
  auto &channel = g_venc_chns[VeChn];
  RK_S32 result = InitVencAttributes(channel, *stVencChnAttr);
  if (result)
    return result;
  stVencChnAttr = &channel.venc_attr.attr;

  /***************************************************************
   * JPEG/MJPEG branch
   * *************************************************************/
  if ((stVencChnAttr->stVencAttr.enType == RK_CODEC_TYPE_JPEG) ||
      (stVencChnAttr->stVencAttr.enType == RK_CODEC_TYPE_MJPEG)) {
    RK_S32 ret;
    if ((stVencChnAttr->stVencAttr.imageType == IMAGE_TYPE_FBC0) ||
        (stVencChnAttr->stVencAttr.imageType == IMAGE_TYPE_FBC2) ||
        (stVencChnAttr->stVencAttr.imageType == IMAGE_TYPE_NV16) ||
        ((stVencChnAttr->stVencAttr.stAttrJpege.u32ZoomWidth) &&
         (stVencChnAttr->stVencAttr.stAttrJpege.u32ZoomWidth !=
          stVencChnAttr->stVencAttr.u32PicWidth))) {
      ret = RkmediaCreateJpegSnapPipeline(&g_venc_chns[VeChn]);
    } else {
      ret = RkmediaCreateJpegLight(&g_venc_chns[VeChn]);
    }
    return ret;
  }

  /***************************************************************
   * AVC/HEVC branch
   * *************************************************************/
  std::string flow_name = "video_enc";
  std::string flow_param;
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkmpp");
  PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE,
                      ImageTypeToString(stVencChnAttr->stVencAttr.imageType));
  PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE,
                      CodecToString(stVencChnAttr->stVencAttr.enType));

  std::string enc_param;
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_WIDTH,
                         stVencChnAttr->stVencAttr.u32PicWidth);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_HEIGHT,
                         stVencChnAttr->stVencAttr.u32PicHeight);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_WIDTH,
                         stVencChnAttr->stVencAttr.u32VirWidth);
  PARAM_STRING_APPEND_TO(enc_param, KEY_BUFFER_VIR_HEIGHT,
                         stVencChnAttr->stVencAttr.u32VirHeight);
  PARAM_STRING_APPEND_TO(enc_param, KEY_ROTATION,
                         stVencChnAttr->stVencAttr.enRotation);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_X, 0);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_Y, 0);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_W,
                         stVencChnAttr->stVencAttr.u32PicWidth);
  PARAM_STRING_APPEND_TO(enc_param, KEY_RECT_H,
                         stVencChnAttr->stVencAttr.u32PicHeight);
  switch (stVencChnAttr->stVencAttr.enType) {
  case RK_CODEC_TYPE_H264:
    PARAM_STRING_APPEND_TO(enc_param, KEY_PROFILE,
                           stVencChnAttr->stVencAttr.u32Profile);
    break;
  default:
    break;
  }

  const auto mode = stVencChnAttr->stRcAttr.enRcMode;
  const auto rates = VencRates::Read(stVencChnAttr->stRcAttr);
  PARAM_STRING_APPEND(enc_param, KEY_COMPRESS_RC_MODE, VencRateMode(mode));
  PARAM_STRING_APPEND_TO(enc_param, KEY_VIDEO_GOP, rates.gop);
  if (VencUsesMaxRate(mode))
    PARAM_STRING_APPEND_TO(enc_param, KEY_COMPRESS_BITRATE_MAX, rates.bitrate);
  else
    PARAM_STRING_APPEND_TO(enc_param, KEY_COMPRESS_BITRATE, rates.bitrate);
  PARAM_STRING_APPEND(enc_param, KEY_FPS_IN,
                      std::to_string(rates.in_num) + "/" +
                          std::to_string(rates.in_den));
  PARAM_STRING_APPEND(enc_param, KEY_FPS,
                      std::to_string(rates.out_num) + "/" +
                          std::to_string(rates.out_den));
  PARAM_STRING_APPEND_TO(enc_param, KEY_FULL_RANGE, 0);

  flow_param = easymedia::JoinFlowParam(flow_param, 1, enc_param);
  g_venc_chns[VeChn].rkmedia_flow = easymedia::REFLECTOR(
      Flow)::Create<easymedia::Flow>("video_enc", flow_param.c_str());
  if (!g_venc_chns[VeChn].rkmedia_flow) {
    return -RK_ERR_VENC_BUSY;
  }
  auto &gop = stVencChnAttr->stGopAttr;
  if (gop.enGopMode != VENC_GOPMODE_NORMALP) {
    RK_S32 ret = SetGopModeLocked(channel, &gop);
    if (ret) {
      channel.rkmedia_flow.reset();
      return ret;
    }
  }
  RkmediaChnInitBuffer(&g_venc_chns[VeChn]);
  g_venc_chns[VeChn].rkmedia_flow->SetOutputCallBack(&g_venc_chns[VeChn],
                                                     FlowOutputCallback);
  if (pipe2(g_venc_chns[VeChn].wake_fd, O_CLOEXEC | O_NONBLOCK) == -1) {
    g_venc_chns[VeChn].wake_fd[0] = -1;
    g_venc_chns[VeChn].wake_fd[1] = -1;
    RKMEDIA_LOGW("Create pipe failed!\n");
  }
  g_venc_chns[VeChn].status = CHN_STATUS_OPEN;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_CreateJpegLightChn(VENC_CHN VeChn,
                                      VENC_CHN_ATTR_S *stVencChnAttr) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;

  if (!stVencChnAttr)
    return -RK_ERR_VENC_NULL_PTR;

  if ((stVencChnAttr->stVencAttr.enType != RK_CODEC_TYPE_JPEG) &&
      (stVencChnAttr->stVencAttr.enType != RK_CODEC_TYPE_MJPEG))
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  std::lock_guard<std::mutex> guard(g_venc_mtx);
  auto &channel = g_venc_chns[VeChn];
  RK_S32 result = InitVencAttributes(channel, *stVencChnAttr);
  return result ? result : RkmediaCreateJpegLight(&channel);
}

RK_S32 RK_MPI_VENC_GetVencChnAttr(VENC_CHN VeChn,
                                  VENC_CHN_ATTR_S *stVencChnAttr) {
  if (!stVencChnAttr)
    return RK_ERR_SYS_ILLEGAL_PARAM;

  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;

  g_venc_mtx.lock();
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN) {
    g_venc_mtx.unlock();
    return -RK_ERR_VENC_NOTREADY;
  }

  memcpy(stVencChnAttr, &g_venc_chns[VeChn].venc_attr.attr,
         sizeof(VENC_CHN_ATTR_S));
  g_venc_mtx.unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_SetVencChnAttr(VENC_CHN VeChn,
                                  VENC_CHN_ATTR_S *stVencChnAttr) {
  if (!stVencChnAttr)
    return RK_ERR_SYS_ILLEGAL_PARAM;
  if (VeChn < 0 || VeChn >= VENC_MAX_CHN_NUM)
    return -RK_ERR_VENC_INVALID_CHNID;

  std::lock_guard<std::mutex> guard(g_venc_mtx);
  auto &ch = g_venc_chns[VeChn];
  if (ch.status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  const auto current = ch.venc_attr.attr;
  const auto &old = current.stVencAttr;
  const auto &v = stVencChnAttr->stVencAttr;
  if (old.enType != v.enType || old.imageType != v.imageType)
    return -RK_ERR_VENC_NOT_SUPPORT;
  if (!ValidVencRotation(v.enRotation) ||
      !ValidVencSize(v.u32PicWidth, v.u32PicHeight, v.u32VirWidth,
                     v.u32VirHeight))
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  const bool video =
      v.enType == RK_CODEC_TYPE_H264 || v.enType == RK_CODEC_TYPE_H265;
  const bool resize =
      v.u32PicWidth != old.u32PicWidth || v.u32PicHeight != old.u32PicHeight ||
      v.u32VirWidth != old.u32VirWidth || v.u32VirHeight != old.u32VirHeight;
  const bool rotate = old.enRotation != v.enRotation;
  if ((resize && ch.venc_attr.bFullFunc) || (rotate && !video))
    return -RK_ERR_VENC_NOT_SUPPORT;
  const auto &rc = stVencChnAttr->stRcAttr;
  const auto &gop = stVencChnAttr->stGopAttr;
  const auto &prior = current.stGopAttr;
  VencRates before = {}, after = {};
  if (v.enType != RK_CODEC_TYPE_JPEG) {
    if (!ValidVencMode(v.enType, rc.enRcMode))
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    before = VencRates::Read(current.stRcAttr);
    after = VencRates::Read(rc);
    if ((after.bitrate != before.bitrate &&
         (!after.bitrate || after.bitrate > INT_MAX)) ||
        (!after.SameFps(before) &&
         (!after.out_num || !after.out_den || after.out_num > 120 ||
          after.out_den > 16 || after.in_num > 120 || after.in_den > 16 ||
          (!after.in_num != !after.in_den))) ||
        (video && after.gop != before.gop &&
         (!after.gop || after.gop > 65536)) ||
        (video && gop.enGopMode >= VENC_GOPMODE_BUTT))
      return -RK_ERR_VENC_ILLEGAL_PARAM;
  }

  // Queue changes in order. Each helper updates its cache only when accepted.
  int ret = 0;
  if (v.enType == RK_CODEC_TYPE_H264 &&
      (v.u32Profile != old.u32Profile ||
       v.stAttrH264e.u32Level != old.stAttrH264e.u32Level))
    ret = SetAvcProfileLocked(ch, v.u32Profile, v.stAttrH264e.u32Level);
  if (!ret && resize)
    ret = SetResolutionLocked(
        ch, {v.u32PicWidth, v.u32PicHeight, v.u32VirWidth, v.u32VirHeight});
  if (!ret && rotate)
    ret = SetRotationLocked(ch, v.enRotation);
  if (ret || v.enType == RK_CODEC_TYPE_JPEG)
    return ret;
  if (rc.enRcMode != current.stRcAttr.enRcMode)
    ret = SetRcModeLocked(ch, rc.enRcMode);
  if (!ret && after.bitrate != before.bitrate) {
    const bool ceiling = VencUsesMaxRate(rc.enRcMode);
    ret = SetBitrateLocked(ch, ceiling ? 0 : after.bitrate, 0,
                           ceiling ? after.bitrate : 0);
  }
  if (!ret && !after.SameFps(before))
    ret = SetFpsLocked(ch, after.out_num, after.out_den, after.in_num,
                       after.in_den);
  if (!ret && video && after.gop != before.gop)
    ret = SetGopLocked(ch, after.gop);
  if (!ret && video &&
      (gop.enGopMode != prior.enGopMode || gop.u32GopSize != prior.u32GopSize ||
       gop.s32IPQpDelta != prior.s32IPQpDelta ||
       gop.u32BgInterval != prior.u32BgInterval ||
       gop.s32ViQpDelta != prior.s32ViQpDelta))
    ret = SetGopModeLocked(ch, &gop);
  return ret;
}

RK_S32 RK_MPI_VENC_SetChnParam(VENC_CHN VeChn,
                               VENC_CHN_PARAM_S *stVencChnParam) {
  if (!stVencChnParam)
    return RK_ERR_SYS_ILLEGAL_PARAM;

  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  auto &ch = g_venc_chns[VeChn];
  if (ch.status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_UNEXIST;
  const auto &v = ch.venc_attr.attr.stVencAttr;
  const auto &crop = stVencChnParam->stCropCfg;
  const auto &r = crop.stRect;
  if (crop.bEnable &&
      (r.s32X < 0 || r.s32Y < 0 || !r.u32Width || !r.u32Height ||
       uint64_t(r.s32X) + r.u32Width > v.u32PicWidth ||
       uint64_t(r.s32Y) + r.u32Height > v.u32PicHeight))
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  VideoResolutionCfg cfg = {};
  cfg.width = v.u32PicWidth;
  cfg.height = v.u32PicHeight;
  cfg.vir_width = v.u32VirWidth;
  cfg.vir_height = v.u32VirHeight;
  cfg.x = crop.bEnable ? r.s32X : 0;
  cfg.y = crop.bEnable ? r.s32Y : 0;
  cfg.w = crop.bEnable ? r.u32Width : v.u32PicWidth;
  cfg.h = crop.bEnable ? r.u32Height : v.u32PicHeight;
  if (video_encoder_set_resolution(ch.rkmedia_flow, &cfg))
    return -RK_ERR_VENC_BUSY;
  ch.venc_attr.param = *stVencChnParam;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_GetChnParam(VENC_CHN VeChn,
                               VENC_CHN_PARAM_S *stVencChnParam) {
  if (!stVencChnParam)
    return RK_ERR_SYS_ILLEGAL_PARAM;
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  memcpy(stVencChnParam, &g_venc_chns[VeChn].venc_attr.param,
         sizeof(VENC_CHN_PARAM_S));
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_GetRcParam(VENC_CHN VeChn, VENC_RC_PARAM_S *pstRcParam) {
  if (!pstRcParam)
    return RK_ERR_SYS_ILLEGAL_PARAM;
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  memcpy(pstRcParam, &g_venc_chns[VeChn].venc_attr.stRcPara,
         sizeof(VENC_RC_PARAM_S));

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_SetRcParam(VENC_CHN VeChn,
                              const VENC_RC_PARAM_S *pstRcParam) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  if (!pstRcParam)
    return -RK_ERR_VENC_NULL_PTR;
  VideoEncoderQp stVencQp = {};

  memcpy(stVencQp.thrd_i, pstRcParam->u32ThrdI,
         RC_TEXTURE_THR_SIZE * sizeof(RK_U32));
  memcpy(stVencQp.thrd_p, pstRcParam->u32ThrdP,
         RC_TEXTURE_THR_SIZE * sizeof(RK_U32));
  stVencQp.row_qp_delta_i = pstRcParam->u32RowQpDeltaI;
  stVencQp.row_qp_delta_p = pstRcParam->u32RowQpDeltaP;

  stVencQp.qp_init = pstRcParam->s32FirstFrameStartQp;
  switch (g_venc_chns[VeChn].venc_attr.attr.stVencAttr.enType) {
  case RK_CODEC_TYPE_H264:
    stVencQp.qp_step = pstRcParam->stParamH264.u32StepQp;
    stVencQp.qp_max = pstRcParam->stParamH264.u32MaxQp;
    stVencQp.qp_min = pstRcParam->stParamH264.u32MinQp;
    stVencQp.qp_max_i = pstRcParam->stParamH264.u32MaxIQp;
    stVencQp.qp_min_i = pstRcParam->stParamH264.u32MinIQp;
    break;
  case RK_CODEC_TYPE_H265:
    stVencQp.qp_step = pstRcParam->stParamH265.u32StepQp;
    stVencQp.qp_max = pstRcParam->stParamH265.u32MaxQp;
    stVencQp.qp_min = pstRcParam->stParamH265.u32MinQp;
    stVencQp.qp_max_i = pstRcParam->stParamH265.u32MaxIQp;
    stVencQp.qp_min_i = pstRcParam->stParamH265.u32MinIQp;
    break;
  default:
    return -RK_ERR_VENC_NOT_SUPPORT;
  }
  int ret = video_encoder_set_qp(g_venc_chns[VeChn].rkmedia_flow, stVencQp);
  if (!ret) {
    memcpy(&g_venc_chns[VeChn].venc_attr.stRcPara, pstRcParam,
           sizeof(VENC_RC_PARAM_S));
  }
  return ret;
}

RK_S32 RK_MPI_VENC_SetJpegParam(VENC_CHN VeChn,
                                const VENC_JPEG_PARAM_S *pstJpegParam) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);

  if (!pstJpegParam)
    return -RK_ERR_VENC_NULL_PTR;

  if (pstJpegParam->u32Qfactor > 99 || !pstJpegParam->u32Qfactor) {
    RKMEDIA_LOGE("[%s] u32Qfactor(%d) is invalid, should be [1, 99]\n",
                 __func__, pstJpegParam->u32Qfactor);
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }

  if ((g_venc_chns[VeChn].status < CHN_STATUS_OPEN) ||
      g_venc_chns[VeChn].rkmedia_flow_list.empty())
    return -RK_ERR_VENC_NOTREADY;

  if (g_venc_chns[VeChn].venc_attr.attr.stVencAttr.enType != RK_CODEC_TYPE_JPEG)
    return -RK_ERR_VENC_NOT_PERM;

  std::shared_ptr<easymedia::Flow> rkmedia_flow =
      g_venc_chns[VeChn].rkmedia_flow_list.back();
  int ret = easymedia::jpeg_encoder_set_qfactor(rkmedia_flow,
                                                pstJpegParam->u32Qfactor);
  return ret;
}

RK_S32 RK_MPI_VENC_SetRcMode(VENC_CHN VeChn, VENC_RC_MODE_E RcMode) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetRcModeLocked(g_venc_chns[VeChn], RcMode);
}

RK_S32 RK_MPI_VENC_SetRcQuality(VENC_CHN VeChn, VENC_RC_QUALITY_E RcQuality) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  static const char *const keys[] = {KEY_HIGHEST, KEY_HIGHER, KEY_HIGH,
                                     KEY_MEDIUM,  KEY_LOW,    KEY_LOWER,
                                     KEY_LOWEST};
  if (static_cast<unsigned>(RcQuality) >= VENC_RC_QUALITY_BUTT)
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  return video_encoder_set_rc_quality(g_venc_chns[VeChn].rkmedia_flow,
                                      keys[RcQuality]);
}

RK_S32 RK_MPI_VENC_SetBitrate(VENC_CHN VeChn, RK_U32 u32BitRate,
                              RK_U32 u32MinBitRate, RK_U32 u32MaxBitRate) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetBitrateLocked(g_venc_chns[VeChn], u32BitRate, u32MinBitRate,
                          u32MaxBitRate);
}

RK_S32 RK_MPI_VENC_RequestIDR(VENC_CHN VeChn, RK_BOOL bInstant _UNUSED) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  return video_encoder_force_idr(g_venc_chns[VeChn].rkmedia_flow);
}

RK_S32 RK_MPI_VENC_SetFps(VENC_CHN VeChn, RK_U8 u8OutNum, RK_U8 u8OutDen,
                          RK_U8 u8InNum, RK_U8 u8InDen) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetFpsLocked(g_venc_chns[VeChn], u8OutNum, u8OutDen, u8InNum, u8InDen);
}
RK_S32 RK_MPI_VENC_SetGop(VENC_CHN VeChn, RK_U32 u32Gop) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetGopLocked(g_venc_chns[VeChn], u32Gop);
}

RK_S32 RK_MPI_VENC_SetAvcProfile(VENC_CHN VeChn, RK_U32 u32Profile,
                                 RK_U32 u32Level) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetAvcProfileLocked(g_venc_chns[VeChn], u32Profile, u32Level);
}

RK_S32 RK_MPI_VENC_InsertUserData(VENC_CHN VeChn, RK_U8 *pu8Data,
                                  RK_U32 u32Len) {

  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  if (u32Len > INT_MAX)
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  return video_encoder_set_userdata(g_venc_chns[VeChn].rkmedia_flow, pu8Data,
                                    static_cast<int>(u32Len));
}

RK_S32 RK_MPI_VENC_GetRoiAttr(VENC_CHN VeChn, VENC_ROI_ATTR_S *pstRoiAttr,
                              RK_S32 roi_index) {
  if (!pstRoiAttr)
    return RK_ERR_SYS_ILLEGAL_PARAM;
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  if (roi_index < 0 || roi_index > 7)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  memcpy(pstRoiAttr, &g_venc_chns[VeChn].venc_attr.astRoiAttr[roi_index],
         sizeof(VENC_ROI_ATTR_S));

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_SetRoiAttr(VENC_CHN VeChn, const VENC_ROI_ATTR_S *pstRoiAttr,
                              RK_S32 region_cnt) {
  int ret = 0;

  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  if (region_cnt < 0 || region_cnt > 8 ||
      (pstRoiAttr == nullptr && region_cnt > 0))
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  if (g_venc_chns[VeChn].venc_attr.attr.stVencAttr.enType !=
          RK_CODEC_TYPE_H264 &&
      g_venc_chns[VeChn].venc_attr.attr.stVencAttr.enType != RK_CODEC_TYPE_H265)
    return -RK_ERR_VENC_NOT_PERM;

  auto &ch = g_venc_chns[VeChn];
  const auto &v = ch.venc_attr.attr.stVencAttr;
  const auto &crop = ch.venc_attr.param.stCropCfg;
  RK_U32 width = crop.bEnable ? crop.stRect.u32Width : v.u32PicWidth;
  RK_U32 height = crop.bEnable ? crop.stRect.u32Height : v.u32PicHeight;
  if (v.enRotation == VENC_ROTATION_90 || v.enRotation == VENC_ROTATION_270)
    std::swap(width, height);

  VENC_ROI_ATTR_S updated[8] = {};
  EncROIRegion regions[8] = {};
  int count = 0;
  for (int i = 0; i < region_cnt; ++i) {
    const auto &roi = pstRoiAttr[i];
    if (!roi.bEnable)
      continue;
    const auto &r = roi.stRect;
    if (roi.u32Index >= 8 || updated[roi.u32Index].bEnable ||
        roi.s32Qp < (roi.bAbsQp ? 0 : -51) || roi.s32Qp > 51 || r.s32X < 0 ||
        r.s32Y < 0 || r.s32X > UINT16_MAX || r.s32Y > UINT16_MAX ||
        !r.u32Width || !r.u32Height || r.u32Width > UINT16_MAX ||
        r.u32Height > UINT16_MAX || uint64_t(r.s32X) + r.u32Width > width ||
        uint64_t(r.s32Y) + r.u32Height > height)
      return -RK_ERR_VENC_ILLEGAL_PARAM;

    updated[roi.u32Index] = roi;
    auto &region = regions[count++];
    region.x = r.s32X;
    region.y = r.s32Y;
    region.w = r.u32Width;
    region.h = r.u32Height;
    region.intra = roi.bIntra;
    region.abs_qp_en = roi.bAbsQp;
    region.qp_area_idx = roi.u32Index;
    region.quality = roi.s32Qp;
    region.area_map_en = 1;
  }
  ret = video_encoder_set_roi_regions(ch.rkmedia_flow, regions, count);
  if (!ret)
    memcpy(ch.venc_attr.astRoiAttr, updated, sizeof(updated));
  return ret ? -RK_ERR_VENC_NOTREADY : RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_SetResolution(VENC_CHN VeChn,
                                 VENC_RESOLUTION_PARAM_S stResolutionParam) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetResolutionLocked(g_venc_chns[VeChn], stResolutionParam);
}

RK_S32 RK_MPI_VENC_SetRotation(VENC_CHN VeChn, VENC_ROTATION_E rotation_rate) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetRotationLocked(g_venc_chns[VeChn], rotation_rate);
}

RK_S32 RK_MPI_VENC_DestroyChn(VENC_CHN VeChn) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;

  auto &channel = g_venc_chns[VeChn];
  if (OutputCallbackScope::Contains(&channel))
    return -RK_ERR_VENC_BUSY;

  std::unique_lock<std::mutex> guard(g_venc_mtx);
  if (channel.status == CHN_STATUS_CLOSED)
    return RK_ERR_SYS_OK;
  if (channel.status != CHN_STATUS_OPEN)
    return -RK_ERR_VENC_BUSY;
  channel.status = CHN_STATUS_STOPPING;
  auto head = std::move(channel.rkmedia_flow);
  decltype(channel.rkmedia_flow_list) stages;
  stages.swap(channel.rkmedia_flow_list);
  guard.unlock();

  // An in-flight callback may need the channel mutex before it can return.
  // Keep the slot unavailable until all workers and pending readers retire.
  (stages.empty() ? head : stages.back())->SetOutputCallBack(nullptr, nullptr);
  RkmediaChnClearBuffer(&channel);
  while (!stages.empty()) {
    auto tail = std::move(stages.back());
    stages.pop_back();
    auto &upstream = stages.empty() ? head : stages.back();
    if (upstream != tail)
      upstream->RemoveDownFlow(tail);
  }
  head.reset();

  guard.lock();
  channel.out_cb = nullptr;
  for (int &fd : channel.wake_fd) {
    if (fd >= 0)
      close(fd);
    fd = -1;
  }
  channel.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_GetFd(VENC_CHN VeChn) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);

  int rcv_fd = 0;
  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN) {
    return -RK_ERR_VENC_NOTREADY;
  }
  rcv_fd = g_venc_chns[VeChn].wake_fd[0];

  return rcv_fd;
}

RK_S32 RK_MPI_VENC_QueryStatus(VENC_CHN VeChn, VENC_CHN_STATUS_S *pstStatus) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);

  if (!pstStatus)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  if ((g_venc_chns[VeChn].status < CHN_STATUS_OPEN) ||
      (!g_venc_chns[VeChn].rkmedia_flow)) {
    return -RK_ERR_VENC_NOTREADY;
  }

  RK_U32 u32BufferTotalCnt = 0;
  RK_U32 u32BufferUsedCnt = 0;
  g_venc_chns[VeChn].rkmedia_flow->GetCachedBufferNum(u32BufferTotalCnt,
                                                      u32BufferUsedCnt);
  pstStatus->u32LeftFrames = u32BufferUsedCnt;
  pstStatus->u32TotalFrames = u32BufferTotalCnt;

  g_venc_chns[VeChn].buffer_list_mtx.lock();
  pstStatus->u32TotalPackets = g_venc_chns[VeChn].buffer_depth.load();
  pstStatus->u32LeftPackets = g_venc_chns[VeChn].buffer_list.size();
  g_venc_chns[VeChn].buffer_list_mtx.unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_SetGopMode(VENC_CHN VeChn, VENC_GOP_ATTR_S *pstGopModeAttr) {
  if (!pstGopModeAttr)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);

  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;
  return SetGopModeLocked(g_venc_chns[VeChn], pstGopModeAttr);
}

RK_S32 RK_MPI_VENC_RGN_Init(VENC_CHN VeChn, VENC_COLOR_TBL_S *stColorTbl) {
  if (VeChn < 0 || VeChn >= VENC_MAX_CHN_NUM)
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  auto &ch = g_venc_chns[VeChn];
  if (ch.status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  const auto codec = ch.venc_attr.attr.stVencAttr.enType;
  if (codec == RK_CODEC_TYPE_JPEG || codec == RK_CODEC_TYPE_MJPEG) {
    // The RGA path takes ARGB directly.
    ch.bColorTblInit = RK_TRUE;
    return RK_ERR_SYS_OK;
  }

  static_assert(PALETTE_TABLE_LEN == VENC_RGN_COLOR_NUM, "palette length");
  const auto sorted = stColorTbl ? stColorTbl->bColorDichotomyEnable : RK_TRUE;
  if (stColorTbl && sorted)
    std::sort(stColorTbl->u32ArgbTbl,
              stColorTbl->u32ArgbTbl + PALETTE_TABLE_LEN);
  const RK_U32 *colors =
      stColorTbl ? stColorTbl->u32ArgbTbl : u32DftARGB8888ColorTbl;
  RK_U32 avuy[PALETTE_TABLE_LEN];
  if (color_tbl_argb_to_avuy(colors, avuy) ||
      video_encoder_set_osd_plt(ch.rkmedia_flow, avuy))
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  memcpy(ch.u32ArgbColorTbl, colors, sizeof(ch.u32ArgbColorTbl));
  ch.bColorDichotomyEnable = sorted;
  ch.bColorTblInit = RK_TRUE;
  return RK_ERR_SYS_OK;
}

static void ConvertBitmap(const RkmediaChannel &ch, const BITMAP_S &bitmap,
                          const OsdRegionData &region) {
  const size_t width = std::min(bitmap.u32Width, region.width);
  const size_t height = std::min(bitmap.u32Height, region.height);
  const auto *pixels = static_cast<const RK_U8 *>(bitmap.pData);
  const auto *colors = ch.u32ArgbColorTbl;
  const auto lookup = ch.bColorDichotomyEnable
                          ? find_argb_color_tbl_by_dichotomy
                          : find_argb_color_tbl_by_order;
  if (width < region.width || height < region.height) {
    const auto transparent =
        find_argb_color_tbl_by_order(colors, PALETTE_TABLE_LEN, 0);
    memset(region.buffer, transparent, size_t(region.width) * region.height);
  }
  for (size_t y = 0; y < height; ++y) {
    auto *row = region.buffer + y * region.width;
    for (size_t x = 0; x < width; ++x) {
      // The public bitmap is a byte buffer with no alignment requirement.
      RK_U32 color;
      memcpy(&color, pixels + (y * bitmap.u32Width + x) * sizeof(color),
             sizeof(color));
      row[x] = lookup(colors, PALETTE_TABLE_LEN, color);
    }
  }
}

enum class VencRegion { Bitmap, Cover, CoverEx, Palette };

static RK_S32 SetVencRegion(VENC_CHN id, const OSD_REGION_INFO_S *info,
                            VencRegion kind, const BITMAP_S *bitmap,
                            const COVER_INFO_S *cover,
                            const OSD_COLOR_PALETTE_BUF_S *palette) {
  if (id < 0 || id >= VENC_MAX_CHN_NUM)
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);
  auto &ch = g_venc_chns[id];
  if (ch.status < CHN_STATUS_OPEN ||
      (kind != VencRegion::CoverEx && !ch.bColorTblInit))
    return -RK_ERR_VENC_NOTREADY;
  if (!info || static_cast<unsigned>(info->enRegionId) >= OSD_REGIONS_CNT)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  const auto &v = ch.venc_attr.attr.stVencAttr;
  const bool jpeg =
      v.enType == RK_CODEC_TYPE_JPEG || v.enType == RK_CODEC_TYPE_MJPEG;
  if (jpeg && kind == VencRegion::Palette)
    return -RK_ERR_VENC_NOT_PERM;
  const bool direct = jpeg || kind == VencRegion::CoverEx;
  OsdRegionData region = {};
  region.region_id = info->enRegionId;
  region.enable = info->u8Enable;
  region.region_type = REGION_TYPE_OVERLAY;
  if (direct)
    region.region_type = kind == VencRegion::Bitmap ? REGION_TYPE_OVERLAY_EX
                                                    : REGION_TYPE_COVER_EX;
  auto &flow = ch.rkmedia_flow_list.empty() ? ch.rkmedia_flow
                                            : ch.rkmedia_flow_list.back();
  if (!region.enable)
    return video_encoder_set_osd_region(flow, &region) ? -RK_ERR_VENC_NOT_PERM
                                                       : RK_ERR_SYS_OK;

  const auto &crop = ch.venc_attr.param.stCropCfg;
  RK_U32 width = crop.bEnable ? crop.stRect.u32Width : v.u32PicWidth;
  RK_U32 height = crop.bEnable ? crop.stRect.u32Height : v.u32PicHeight;
  if (jpeg && ch.venc_attr.bFullFunc && v.stAttrJpege.u32ZoomWidth) {
    width = v.stAttrJpege.u32ZoomWidth;
    height = v.stAttrJpege.u32ZoomHeight;
  }
  if (v.enRotation == VENC_ROTATION_90 || v.enRotation == VENC_ROTATION_270)
    std::swap(width, height);

  region.pos_x = info->u32PosX;
  region.pos_y = info->u32PosY;
  region.width = info->u32Width;
  region.height = info->u32Height;
  region.inverse = info->u8Inverse;
  const unsigned alignment = direct ? 2 : 16;
  const uint64_t count = uint64_t(region.width) * region.height;
  const int planes = direct ? (kind == VencRegion::Bitmap ? 4 : 0) : 1;
  if (!count || region.pos_x % alignment || region.pos_y % alignment ||
      region.width % alignment || region.height % alignment ||
      uint64_t(region.pos_x) + region.width > width ||
      uint64_t(region.pos_y) + region.height > height ||
      count > (INT_MAX - sizeof(region)) / std::max(planes, 1))
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  std::unique_ptr<RK_U8, decltype(&free)> data(nullptr, free);
  if (kind == VencRegion::Palette) {
    if (!palette || !palette->pIdBuf || palette->u32Width != region.width ||
        palette->u32Height != region.height)
      return -RK_ERR_VENC_ILLEGAL_PARAM;
    region.buffer = static_cast<RK_U8 *>(palette->pIdBuf);
  } else {
    if (kind == VencRegion::Bitmap) {
      if (!bitmap || !bitmap->pData || !bitmap->u32Width ||
          !bitmap->u32Height ||
          uint64_t(bitmap->u32Width) * bitmap->u32Height >
              SIZE_MAX / sizeof(RK_U32))
        return -RK_ERR_VENC_ILLEGAL_PARAM;
      if (bitmap->enPixelFormat != PIXEL_FORMAT_ARGB_8888)
        return -RK_ERR_VENC_NOT_SUPPORT;
      if (direct && (bitmap->u32Width != region.width ||
                     bitmap->u32Height != region.height))
        return -RK_ERR_VENC_ILLEGAL_PARAM;
      region.buffer = static_cast<RK_U8 *>(bitmap->pData);
    } else {
      if (!cover)
        return -RK_ERR_VENC_ILLEGAL_PARAM;
      if (cover->enPixelFormat != PIXEL_FORMAT_ARGB_8888)
        return -RK_ERR_VENC_NOT_SUPPORT;
      region.cover_color = cover->u32Color;
    }
    if (!direct) {
      data.reset(static_cast<RK_U8 *>(malloc(count)));
      if (!data)
        return -RK_ERR_VENC_NOMEM;
      region.buffer = data.get();
      if (kind == VencRegion::Bitmap) {
        ConvertBitmap(ch, *bitmap, region);
      } else {
        const auto color = find_argb_color_tbl_by_order(
            ch.u32ArgbColorTbl, PALETTE_TABLE_LEN, region.cover_color);
        memset(region.buffer, color, count);
      }
    }
  }
  return video_encoder_set_osd_region(flow, &region, planes)
             ? -RK_ERR_VENC_NOT_PERM
             : RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_RGN_SetBitMap(VENC_CHN id, const OSD_REGION_INFO_S *info,
                                 const BITMAP_S *bitmap) {
  return SetVencRegion(id, info, VencRegion::Bitmap, bitmap, nullptr, nullptr);
}

RK_S32 RK_MPI_VENC_RGN_SetCover(VENC_CHN id, const OSD_REGION_INFO_S *info,
                                const COVER_INFO_S *cover) {
  return SetVencRegion(id, info, VencRegion::Cover, nullptr, cover, nullptr);
}

RK_S32 RK_MPI_VENC_RGN_SetCoverEx(VENC_CHN id, const OSD_REGION_INFO_S *info,
                                  const COVER_INFO_S *cover) {
  return SetVencRegion(id, info, VencRegion::CoverEx, nullptr, cover, nullptr);
}

RK_S32 RK_MPI_VENC_RGN_SetPaletteId(VENC_CHN id, const OSD_REGION_INFO_S *info,
                                    const OSD_COLOR_PALETTE_BUF_S *palette) {
  return SetVencRegion(id, info, VencRegion::Palette, nullptr, nullptr,
                       palette);
}

RK_S32 RK_MPI_VENC_StartRecvFrame(VENC_CHN VeChn,
                                  const VENC_RECV_PIC_PARAM_S *pstRecvParam) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);

  if (!pstRecvParam)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  if (!g_venc_chns[VeChn].rkmedia_flow)
    return -RK_ERR_VENC_NOTREADY;

  g_venc_chns[VeChn].rkmedia_flow->SetRunTimes(pstRecvParam->s32RecvPicNum);

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VENC_SetSuperFrameStrategy(
    VENC_CHN VeChn, const VENC_SUPERFRAME_CFG_S *pstSuperFrmParam) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);

  if (!pstSuperFrmParam)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  if (!g_venc_chns[VeChn].rkmedia_flow)
    return -RK_ERR_VENC_NOTREADY;

  VencSuperFrmCfg rkmedia_super_frm_cfg;
  switch (pstSuperFrmParam->enSuperFrmMode) {
  case SUPERFRM_NONE:
    rkmedia_super_frm_cfg.SuperFrmMode = RKMEDIA_SUPERFRM_NONE;
    break;
  case SUPERFRM_DISCARD:
    rkmedia_super_frm_cfg.SuperFrmMode = RKMEDIA_SUPERFRM_DISCARD;
    break;
  case SUPERFRM_REENCODE:
    rkmedia_super_frm_cfg.SuperFrmMode = RKMEDIA_SUPERFRM_REENCODE;
    break;
  default:
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }
  switch (pstSuperFrmParam->enRcPriority) {
  case VENC_RC_PRIORITY_BITRATE_FIRST:
    rkmedia_super_frm_cfg.RcPriority = RKMEDIA_VENC_RC_PRIORITY_BITRATE_FIRST;
    break;
  case VENC_RC_PRIORITY_FRAMEBITS_FIRST:
    rkmedia_super_frm_cfg.RcPriority = RKMEDIA_VENC_RC_PRIORITY_FRAMEBITS_FIRST;
    break;
  default:
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  }
  rkmedia_super_frm_cfg.SuperIFrmBitsThr =
      pstSuperFrmParam->u32SuperIFrmBitsThr;
  rkmedia_super_frm_cfg.SuperPFrmBitsThr =
      pstSuperFrmParam->u32SuperPFrmBitsThr;
  int ret = easymedia::video_encoder_set_super_frame(
      g_venc_chns[VeChn].rkmedia_flow, &rkmedia_super_frm_cfg);
  if (ret)
    return -RK_ERR_VENC_ILLEGAL_PARAM;
  g_venc_chns[VeChn].venc_attr.super_frame = *pstSuperFrmParam;

  return RK_ERR_SYS_OK;
}

RK_S32
RK_MPI_VENC_GetSuperFrameStrategy(VENC_CHN VeChn,
                                  VENC_SUPERFRAME_CFG_S *pstSuperFrmParam) {
  if ((VeChn < 0) || (VeChn >= VENC_MAX_CHN_NUM))
    return -RK_ERR_VENC_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_venc_mtx);

  if (!pstSuperFrmParam)
    return -RK_ERR_VENC_ILLEGAL_PARAM;

  if (g_venc_chns[VeChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VENC_NOTREADY;

  if (!g_venc_chns[VeChn].rkmedia_flow)
    return -RK_ERR_VENC_NOTREADY;

  *pstSuperFrmParam = g_venc_chns[VeChn].venc_attr.super_frame;

  return RK_ERR_SYS_OK;
}

/********************************************************************
 * Ai api
 ********************************************************************/
static std::shared_ptr<easymedia::Flow>
create_flow(const std::string &flow_name, const std::string &flow_param,
            const std::string &elem_param) {
  auto &&param = easymedia::JoinFlowParam(flow_param, 1, elem_param);
  auto ret = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      flow_name.c_str(), param.c_str());
  if (!ret)
    RKMEDIA_LOGE("Create flow %s failed\n", flow_name.c_str());
  return ret;
}

static std::shared_ptr<easymedia::Flow>
create_alsa_flow(std::string aud_in_path, SampleInfo &info, bool capture,
                 AI_LAYOUT_E enAiLayout) {
  std::string flow_name;
  std::string flow_param;
  std::string sub_param;
  std::string stream_name;

  if (capture) {
    // default sync mode
    flow_name = "source_stream";
    stream_name = "alsa_capture_stream";
  } else {
    flow_name = "output_stream";
    stream_name = "alsa_playback_stream";
    PARAM_STRING_APPEND(flow_param, KEK_THREAD_SYNC_MODEL, KEY_ASYNCCOMMON);
    PARAM_STRING_APPEND(flow_param, KEK_INPUT_MODEL, KEY_BLOCKING);
    PARAM_STRING_APPEND_TO(flow_param, KEY_INPUT_CACHE_NUM, 10);
  }

  PARAM_STRING_APPEND(flow_param, KEY_NAME, stream_name);
  PARAM_STRING_APPEND(sub_param, KEY_DEVICE, aud_in_path);
  PARAM_STRING_APPEND(sub_param, KEY_SAMPLE_FMT, SampleFmtToString(info.fmt));
  PARAM_STRING_APPEND_TO(sub_param, KEY_CHANNELS, info.channels);
  PARAM_STRING_APPEND_TO(sub_param, KEY_FRAMES, info.nb_samples);
  PARAM_STRING_APPEND_TO(sub_param, KEY_SAMPLE_RATE, info.sample_rate);
  PARAM_STRING_APPEND_TO(sub_param, KEY_LAYOUT, enAiLayout);

  auto audio_source_flow = create_flow(flow_name, flow_param, sub_param);
  return audio_source_flow;
}

// Keep the device name valid between SetChnAttr and EnableChn.
static std::string g_ai_nodes[AI_MAX_CHN_NUM];
static std::string g_ao_nodes[AO_MAX_CHN_NUM];

static void CopyVqePath(char (&dst)[MAX_FILE_PATH_LEN],
                        const char (&src)[MAX_FILE_PATH_LEN]) {
  const size_t n = strnlen(src, sizeof(dst) - 1);
  memcpy(dst, src, n);
  memset(dst + n, 0, sizeof(dst) - n);
}

template <typename Attr>
static bool ValidAudioAttr(const Attr &attr) {
  return attr.enSampleFormat >= RK_SAMPLE_FMT_U8 &&
         attr.enSampleFormat < RK_SAMPLE_FMT_NB && attr.u32Channels &&
         attr.u32Channels <= INT_MAX && attr.u32SampleRate &&
         attr.u32SampleRate <= INT_MAX && attr.u32NbSamples <= INT_MAX;
}

RK_S32 RK_MPI_AI_SetChnAttr(AI_CHN AiChn, const AI_CHN_ATTR_S *pstAttr) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;

  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (!pstAttr || !pstAttr->pcAudioNode)
    return -RK_ERR_SYS_NOT_PERM;
  if (!ValidAudioAttr(*pstAttr) || !pstAttr->u32NbSamples)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  if (g_ai_chns[AiChn].status != CHN_STATUS_CLOSED) {
    return -RK_ERR_AI_BUSY;
  }

  auto &attr = g_ai_chns[AiChn].ai_attr.attr;
  g_ai_nodes[AiChn] = pstAttr->pcAudioNode;
  attr = *pstAttr;
  attr.pcAudioNode = nullptr;
  g_ai_chns[AiChn].status = CHN_STATUS_READY;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AI_EnableChn(AI_CHN AiChn) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;

  RKMEDIA_LOGI("%s: Enable AI[%d] Start...\n", __func__, AiChn);
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status != CHN_STATUS_READY) {
    return (g_ai_chns[AiChn].status > CHN_STATUS_READY) ? -RK_ERR_AI_EXIST
                                                        : -RK_ERR_AI_NOT_CONFIG;
  }
  SampleInfo info = {};
  info.channels = g_ai_chns[AiChn].ai_attr.attr.u32Channels;
  info.fmt = (SampleFormat)g_ai_chns[AiChn].ai_attr.attr.enSampleFormat;
  info.nb_samples = g_ai_chns[AiChn].ai_attr.attr.u32NbSamples;
  info.sample_rate = g_ai_chns[AiChn].ai_attr.attr.u32SampleRate;
  g_ai_chns[AiChn].rkmedia_flow =
      create_alsa_flow(g_ai_nodes[AiChn], info, RK_TRUE,
                       g_ai_chns[AiChn].ai_attr.attr.enAiLayout);
  if (!g_ai_chns[AiChn].rkmedia_flow) {
    return -RK_ERR_AI_BUSY;
  }
  RkmediaChnInitBuffer(&g_ai_chns[AiChn]);
  g_ai_chns[AiChn].rkmedia_flow->SetOutputCallBack(&g_ai_chns[AiChn],
                                                   FlowOutputCallback);
  g_ai_chns[AiChn].status = CHN_STATUS_OPEN;
  RKMEDIA_LOGI("%s: Enable AI[%d] End...\n", __func__, AiChn);

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AI_DisableChn(AI_CHN AiChn) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;

  RKMEDIA_LOGI("%s: Disable AI[%d] Start...\n", __func__, AiChn);
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status == CHN_STATUS_BIND) {
    return -RK_ERR_AI_BUSY;
  }

  g_ai_chns[AiChn].rkmedia_flow.reset();
  RkmediaChnClearBuffer(&g_ai_chns[AiChn]);
  g_ai_nodes[AiChn].clear();
  g_ai_chns[AiChn].status = CHN_STATUS_CLOSED;
  RKMEDIA_LOGI("%s: Disable AI[%d] End...\n", __func__, AiChn);

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AI_SetVolume(AI_CHN AiChn, RK_S32 s32Volume) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  return g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::S_ALSA_VOLUME, &s32Volume);
}

RK_S32 RK_MPI_AI_GetVolume(AI_CHN AiChn, RK_S32 *ps32Volume) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  if (!ps32Volume)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  return g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::G_ALSA_VOLUME, ps32Volume);
}

RK_S32 RK_MPI_AI_StartStream(AI_CHN AiChn) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;

  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status < CHN_STATUS_OPEN) {
    return -RK_ERR_AI_BUSY;
  }

  if (!g_ai_chns[AiChn].rkmedia_flow) {
    return -RK_ERR_AI_NOTOPEN;
  }

  g_ai_chns[AiChn].rkmedia_flow->StartStream();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AI_EnableVqe(AI_CHN AiChn) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  int bEnable = RK_TRUE;
  return g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::S_VQE_ENABLE, &bEnable);
}

RK_S32 RK_MPI_AI_DisableVqe(AI_CHN AiChn) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  int bEnable = RK_FALSE;
  return g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::S_VQE_ENABLE, &bEnable);
}

RK_S32 RK_MPI_AI_SetTalkVqeAttr(AI_CHN AiChn,
                                AI_TALKVQE_CONFIG_S *pstVqeConfig) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  if (!pstVqeConfig)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  VQE_CONFIG_S config = {};
  config.u32VQEMode = VQE_MODE_AI_TALK;
  config.stAiTalkConfig.u32OpenMask = pstVqeConfig->u32OpenMask;
  config.stAiTalkConfig.s32FrameSample = pstVqeConfig->s32FrameSample;
  config.stAiTalkConfig.s32WorkSampleRate = pstVqeConfig->s32WorkSampleRate;
  CopyVqePath(config.stAiTalkConfig.aParamFilePath, pstVqeConfig->aParamFilePath);
  return g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::S_VQE_ATTR, &config);
}

RK_S32 RK_MPI_AI_GetTalkVqeAttr(AI_CHN AiChn,
                                AI_TALKVQE_CONFIG_S *pstVqeConfig) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  if (!pstVqeConfig)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  VQE_CONFIG_S config = {};
  int ret = g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::G_VQE_ATTR, &config);
  if (ret)
    return ret;
  if (config.u32VQEMode != VQE_MODE_AI_TALK)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  pstVqeConfig->u32OpenMask = config.stAiTalkConfig.u32OpenMask;
  pstVqeConfig->s32FrameSample = config.stAiTalkConfig.s32FrameSample;
  pstVqeConfig->s32WorkSampleRate = config.stAiTalkConfig.s32WorkSampleRate;
  CopyVqePath(pstVqeConfig->aParamFilePath, config.stAiTalkConfig.aParamFilePath);
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AI_SetRecordVqeAttr(AI_CHN AiChn,
                                  AI_RECORDVQE_CONFIG_S *pstVqeConfig) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  if (!pstVqeConfig)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  VQE_CONFIG_S config = {};
  config.u32VQEMode = VQE_MODE_AI_RECORD;
  config.stAiRecordConfig.u32OpenMask = pstVqeConfig->u32OpenMask;
  config.stAiRecordConfig.s32FrameSample = pstVqeConfig->s32FrameSample;
  config.stAiRecordConfig.s32WorkSampleRate = pstVqeConfig->s32WorkSampleRate;
  config.stAiRecordConfig.stAnrConfig.fPostAddGain =
      pstVqeConfig->stAnrConfig.fPostAddGain;
  config.stAiRecordConfig.stAnrConfig.fGmin = pstVqeConfig->stAnrConfig.fGmin;
  config.stAiRecordConfig.stAnrConfig.fNoiseFactor =
      pstVqeConfig->stAnrConfig.fNoiseFactor;
  return g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::S_VQE_ATTR, &config);
}

RK_S32 RK_MPI_AI_GetRecordVqeAttr(AI_CHN AiChn,
                                  AI_RECORDVQE_CONFIG_S *pstVqeConfig) {
  if ((AiChn < 0) || (AiChn >= AI_MAX_CHN_NUM))
    return -RK_ERR_AI_INVALID_CHNID;
  if (!pstVqeConfig)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ai_mtx);
  if (g_ai_chns[AiChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AI_NOTOPEN;
  }
  VQE_CONFIG_S config = {};
  int ret = g_ai_chns[AiChn].rkmedia_flow->Control(easymedia::G_VQE_ATTR, &config);
  if (ret)
    return ret;
  if (config.u32VQEMode != VQE_MODE_AI_RECORD)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  pstVqeConfig->u32OpenMask = config.stAiRecordConfig.u32OpenMask;
  pstVqeConfig->s32FrameSample = config.stAiRecordConfig.s32FrameSample;
  pstVqeConfig->s32WorkSampleRate = config.stAiRecordConfig.s32WorkSampleRate;
  pstVqeConfig->stAnrConfig.fPostAddGain =
      config.stAiRecordConfig.stAnrConfig.fPostAddGain;
  pstVqeConfig->stAnrConfig.fGmin = config.stAiRecordConfig.stAnrConfig.fGmin;
  pstVqeConfig->stAnrConfig.fNoiseFactor =
      config.stAiRecordConfig.stAnrConfig.fNoiseFactor;
  return RK_ERR_SYS_OK;
}
/********************************************************************
 * Ao api
 ********************************************************************/
RK_S32 RK_MPI_AO_SetChnAttr(AO_CHN AoChn, const AO_CHN_ATTR_S *pstAttr) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;

  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (!pstAttr || !pstAttr->pcAudioNode)
    return -RK_ERR_SYS_NOT_PERM;
  if (!ValidAudioAttr(*pstAttr))
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  if (g_ao_chns[AoChn].status != CHN_STATUS_CLOSED) {
    return -RK_ERR_AO_BUSY;
  }

  auto &attr = g_ao_chns[AoChn].ao_attr.attr;
  g_ao_nodes[AoChn] = pstAttr->pcAudioNode;
  attr = *pstAttr;
  attr.pcAudioNode = nullptr;
  g_ao_chns[AoChn].status = CHN_STATUS_READY;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AO_EnableChn(AO_CHN AoChn) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;
  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status != CHN_STATUS_READY) {
    return (g_ao_chns[AoChn].status > CHN_STATUS_READY) ? -RK_ERR_AO_BUSY
                                                        : -RK_ERR_AO_NOTREADY;
  }

  RKMEDIA_LOGI("%s: Enable AO[%d] Start...\n", __func__, AoChn);
  SampleInfo info = {};
  info.channels = g_ao_chns[AoChn].ao_attr.attr.u32Channels;
  info.fmt = (SampleFormat)g_ao_chns[AoChn].ao_attr.attr.enSampleFormat;
  info.nb_samples = g_ao_chns[AoChn].ao_attr.attr.u32NbSamples;
  info.sample_rate = g_ao_chns[AoChn].ao_attr.attr.u32SampleRate;
  g_ao_chns[AoChn].rkmedia_flow =
      create_alsa_flow(g_ao_nodes[AoChn], info,
                       RK_FALSE, AI_LAYOUT_NORMAL);
  if (!g_ao_chns[AoChn].rkmedia_flow) {
    return -RK_ERR_AO_BUSY;
  }
  g_ao_chns[AoChn].status = CHN_STATUS_OPEN;
  RkmediaChnInitBuffer(&g_ao_chns[AoChn]);
  RKMEDIA_LOGI("%s: Enable AO[%d] End...\n", __func__, AoChn);

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AO_DisableChn(AO_CHN AoChn) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;

  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status == CHN_STATUS_BIND) {
    return -RK_ERR_AO_BUSY;
  }
  RKMEDIA_LOGI("%s: Disable AO[%d] Start...\n", __func__, AoChn);
  g_ao_chns[AoChn].rkmedia_flow.reset();
  RkmediaChnClearBuffer(&g_ao_chns[AoChn]);
  g_ao_nodes[AoChn].clear();
  g_ao_chns[AoChn].status = CHN_STATUS_CLOSED;
  RKMEDIA_LOGI("%s: Disable AO[%d] End...\n", __func__, AoChn);

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AO_QueryChnStat(AO_CHN AoChn, AO_CHN_STATE_S *pstStatus) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;

  if (!pstStatus)
    return -RK_ERR_AO_ILLEGAL_PARAM;

  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if ((g_ao_chns[AoChn].status < CHN_STATUS_OPEN) ||
      (!g_ao_chns[AoChn].rkmedia_flow)) {
    return -RK_ERR_AO_BUSY;
  }

  RK_U32 u32BufferTotalCnt = 0;
  RK_U32 u32BufferUsedCnt = 0;
  RK_U32 u32BufferFreeCnt = 0;
  g_ao_chns[AoChn].rkmedia_flow->GetCachedBufferNum(u32BufferTotalCnt,
                                                    u32BufferUsedCnt);

  u32BufferFreeCnt = u32BufferTotalCnt - u32BufferUsedCnt;
  pstStatus->u32ChnTotalNum = u32BufferTotalCnt;
  pstStatus->u32ChnFreeNum = u32BufferFreeCnt;
  pstStatus->u32ChnBusyNum = u32BufferUsedCnt;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AO_ClearChnBuf(AO_CHN AoChn) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;

  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if ((g_ao_chns[AoChn].status < CHN_STATUS_OPEN) ||
      (!g_ao_chns[AoChn].rkmedia_flow)) {
    return -RK_ERR_AO_BUSY;
  }

  g_ao_chns[AoChn].rkmedia_flow->ClearCachedBuffers();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AO_SetVolume(AO_CHN AoChn, RK_S32 s32Volume) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;
  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AO_NOTOPEN;
  }
  return g_ao_chns[AoChn].rkmedia_flow->Control(easymedia::S_ALSA_VOLUME, &s32Volume);
}

RK_S32 RK_MPI_AO_GetVolume(AO_CHN AoChn, RK_S32 *ps32Volume) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;
  if (!ps32Volume)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AO_NOTOPEN;
  }
  return g_ao_chns[AoChn].rkmedia_flow->Control(easymedia::G_ALSA_VOLUME, ps32Volume);
}

RK_S32 RK_MPI_AO_EnableVqe(AO_CHN AoChn) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;
  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AO_NOTOPEN;
  }
  int bEnable = RK_TRUE;
  return g_ao_chns[AoChn].rkmedia_flow->Control(easymedia::S_VQE_ENABLE, &bEnable);
}

RK_S32 RK_MPI_AO_DisableVqe(AO_CHN AoChn) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;
  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AO_NOTOPEN;
  }
  int bEnable = RK_FALSE;
  return g_ao_chns[AoChn].rkmedia_flow->Control(easymedia::S_VQE_ENABLE, &bEnable);
}

RK_S32 RK_MPI_AO_SetVqeAttr(AO_CHN AoChn, AO_VQE_CONFIG_S *pstVqeConfig) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;
  if (!pstVqeConfig)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AO_NOTOPEN;
  }
  VQE_CONFIG_S config = {};
  config.u32VQEMode = VQE_MODE_AO;
  config.stAoConfig.u32OpenMask = pstVqeConfig->u32OpenMask;
  config.stAoConfig.s32FrameSample = pstVqeConfig->s32FrameSample;
  config.stAoConfig.s32WorkSampleRate = pstVqeConfig->s32WorkSampleRate;
  CopyVqePath(config.stAoConfig.aParamFilePath, pstVqeConfig->aParamFilePath);
  return g_ao_chns[AoChn].rkmedia_flow->Control(easymedia::S_VQE_ATTR, &config);
}

RK_S32 RK_MPI_AO_GetVqeAttr(AO_CHN AoChn, AO_VQE_CONFIG_S *pstVqeConfig) {
  if ((AoChn < 0) || (AoChn >= AO_MAX_CHN_NUM))
    return -RK_ERR_AO_INVALID_CHNID;
  if (!pstVqeConfig)
    return -RK_ERR_SYS_NULL_PTR;
  std::lock_guard<std::mutex> lock(g_ao_mtx);
  if (g_ao_chns[AoChn].status <= CHN_STATUS_READY) {
    return -RK_ERR_AO_NOTOPEN;
  }

  VQE_CONFIG_S config = {};
  int ret = g_ao_chns[AoChn].rkmedia_flow->Control(easymedia::G_VQE_ATTR, &config);
  if (ret)
    return ret;
  if (config.u32VQEMode != VQE_MODE_AO)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  pstVqeConfig->u32OpenMask = config.stAoConfig.u32OpenMask;
  pstVqeConfig->s32FrameSample = config.stAoConfig.s32FrameSample;
  pstVqeConfig->s32WorkSampleRate = config.stAoConfig.s32WorkSampleRate;
  CopyVqePath(pstVqeConfig->aParamFilePath, config.stAoConfig.aParamFilePath);
  return RK_ERR_SYS_OK;
}

/********************************************************************
 * Aenc api
 ********************************************************************/
RK_S32 RK_MPI_AENC_CreateChn(AENC_CHN AencChn, const AENC_CHN_ATTR_S *pstAttr) {
  if ((AencChn < 0) || (AencChn >= AENC_MAX_CHN_NUM))
    return -RK_ERR_AENC_INVALID_CHNID;

  if (!pstAttr)
    return -RK_ERR_SYS_NOT_PERM;
  std::lock_guard<std::mutex> guard(g_aenc_mtx);
  auto &channel = g_aenc_chns[AencChn];

  if (channel.status != CHN_STATUS_CLOSED)
    return -RK_ERR_AENC_BUSY;

  CODEC_TYPE_E codec_type = pstAttr->enCodecType;
  RK_S32 nb_sample = 0;
  RK_S32 channels = 0;
  RK_S32 sample_rate = 0;
  SAMPLE_FORMAT_E sample_format;
  switch (codec_type) {
  case RK_CODEC_TYPE_G711A:
    sample_format = RK_SAMPLE_FMT_S16;
    nb_sample = pstAttr->stAencG711A.u32NbSample;
    channels = pstAttr->stAencG711A.u32Channels;
    sample_rate = pstAttr->stAencG711A.u32SampleRate;
    break;
  case RK_CODEC_TYPE_G711U:
    sample_format = RK_SAMPLE_FMT_S16;
    nb_sample = pstAttr->stAencG711U.u32NbSample;
    channels = pstAttr->stAencG711U.u32Channels;
    sample_rate = pstAttr->stAencG711U.u32SampleRate;
    break;
  case RK_CODEC_TYPE_MP2:
    sample_format = RK_SAMPLE_FMT_S16;
    channels = pstAttr->stAencMP2.u32Channels;
    sample_rate = pstAttr->stAencMP2.u32SampleRate;
    break;
  case RK_CODEC_TYPE_AAC:
    sample_format = RK_SAMPLE_FMT_FLTP;
    channels = pstAttr->stAencAAC.u32Channels;
    sample_rate = pstAttr->stAencAAC.u32SampleRate;
    break;
  case RK_CODEC_TYPE_G726:
    sample_format = RK_SAMPLE_FMT_S16;
    channels = pstAttr->stAencG726.u32Channels;
    sample_rate = pstAttr->stAencG726.u32SampleRate;
    break;
  default:
    return -RK_ERR_AENC_CODEC_NOT_SUPPORT;
  }
  std::string param;
  PARAM_STRING_APPEND(param, KEY_NAME, "ffmpeg_aud");
  PARAM_STRING_APPEND(param, KEY_OUTPUTDATATYPE, CodecToString(codec_type));
  PARAM_STRING_APPEND(param, KEY_INPUTDATATYPE,
                      SampleFormatToString(sample_format));

  MediaConfig enc_config = {};
  SampleInfo aud_info = {(SampleFormat)sample_format, channels, sample_rate,
                         nb_sample};
  auto &ac = enc_config.aud_cfg;
  ac.sample_info = aud_info;
  ac.bit_rate = pstAttr->u32Bitrate;
  enc_config.type = Type::Audio;

  auto enc_param = easymedia::to_param_string(enc_config, CodecToString(codec_type));
  param = easymedia::JoinFlowParam(param, 1, enc_param);
  RKMEDIA_LOGD("#AENC Flow Params:%s\n", param.c_str());
  channel.rkmedia_flow = easymedia::REFLECTOR(
      Flow)::Create<easymedia::Flow>("audio_enc", param.c_str());
  if (!channel.rkmedia_flow)
    return -RK_ERR_AENC_BUSY;
  int fds[2];
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0) {
    channel.rkmedia_flow.reset();
    return -RK_ERR_AENC_BUSY;
  }
  channel.wake_fd[0] = fds[0];
  channel.wake_fd[1] = fds[1];
  channel.aenc_attr.attr = *pstAttr;
  RkmediaChnInitBuffer(&channel);
  channel.rkmedia_flow->SetOutputCallBack(&channel, FlowOutputCallback);

  channel.status = CHN_STATUS_OPEN;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AENC_DestroyChn(AENC_CHN AencChn) {
  if ((AencChn < 0) || (AencChn >= AENC_MAX_CHN_NUM))
    return -RK_ERR_AENC_INVALID_CHNID;

  std::lock_guard<std::mutex> guard(g_aenc_mtx);
  auto &channel = g_aenc_chns[AencChn];
  if (channel.status == CHN_STATUS_BIND) {
    return -RK_ERR_AENC_BUSY;
  }

  channel.rkmedia_flow.reset();
  channel.out_cb = nullptr;
  RkmediaChnClearBuffer(&channel);
  channel.status = CHN_STATUS_CLOSED;
  if (channel.wake_fd[0] >= 0) {
    close(channel.wake_fd[0]);
    channel.wake_fd[0] = -1;
  }
  if (channel.wake_fd[1] >= 0) {
    close(channel.wake_fd[1]);
    channel.wake_fd[1] = -1;
  }

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_AENC_GetFd(AENC_CHN AencChn) {
  if ((AencChn < 0) || (AencChn >= AENC_MAX_CHN_NUM))
    return -RK_ERR_AENC_INVALID_CHNID;

  std::lock_guard<std::mutex> guard(g_aenc_mtx);
  auto &channel = g_aenc_chns[AencChn];
  if (channel.status < CHN_STATUS_OPEN)
    return -RK_ERR_AENC_NOTREADY;
  return channel.wake_fd[0];
}

/********************************************************************
 * Algorithm::Move Detection api
 ********************************************************************/
static bool DetectionRect(const RECT_S &r, RK_U32 width, RK_U32 height) {
  return r.s32X >= 0 && r.s32Y >= 0 && r.u32Width && r.u32Height &&
         r.u32Width <= width && r.u32Height <= height &&
         static_cast<RK_U32>(r.s32X) <= width - r.u32Width &&
         static_cast<RK_U32>(r.s32Y) <= height - r.u32Height;
}

static ImageRect ToImageRect(const RECT_S &r) {
  return {r.s32X, r.s32Y, static_cast<int>(r.u32Width),
          static_cast<int>(r.u32Height)};
}

static std::shared_ptr<Flow>
CreateDetector(bool motion, IMAGE_TYPE_E type, RK_U32 width, RK_U32 height,
               RK_U16 sensitivity, const RECT_S *rects, int count) {
  auto name = motion ? "move_detec" : "occlusion_detec";
  std::string outer, args, regions;
  PARAM_STRING_APPEND(outer, KEY_NAME, name);
  PARAM_STRING_APPEND(outer, KEY_INPUTDATATYPE, ImageTypeToString(type));
  PARAM_STRING_APPEND(outer, KEY_OUTPUTDATATYPE, "NULL");
  for (int i = 0; i < count; ++i)
    regions += ImageRectToString(ToImageRect(rects[i]));
  if (motion) {
    PARAM_STRING_APPEND_TO(args, KEY_MD_SINGLE_REF, 1);
    PARAM_STRING_APPEND_TO(args, KEY_MD_SENSITIVITY, sensitivity);
    PARAM_STRING_APPEND_TO(args, KEY_MD_ORI_WIDTH, width);
    PARAM_STRING_APPEND_TO(args, KEY_MD_ORI_HEIGHT, height);
    PARAM_STRING_APPEND_TO(args, KEY_MD_DS_WIDTH, width);
    PARAM_STRING_APPEND_TO(args, KEY_MD_DS_HEIGHT, height);
    PARAM_STRING_APPEND_TO(args, KEY_MD_ROI_CNT, count);
    PARAM_STRING_APPEND(args, KEY_MD_ROI_RECT, regions);
  } else {
    PARAM_STRING_APPEND_TO(args, KEY_OD_SENSITIVITY, sensitivity);
    PARAM_STRING_APPEND_TO(args, KEY_OD_WIDTH, width);
    PARAM_STRING_APPEND_TO(args, KEY_OD_HEIGHT, height);
    PARAM_STRING_APPEND_TO(args, KEY_OD_ROI_CNT, count);
    PARAM_STRING_APPEND(args, KEY_OD_ROI_RECT, regions);
  }
  auto param = JoinFlowParam(outer, 1, args);
  return REFLECTOR(Flow)::Create<Flow>(name, param.c_str());
}

static bool ValidDetector(IMAGE_TYPE_E type, RK_U32 width, RK_U32 height,
                          RK_U16 sensitivity, const RECT_S *rects, int count) {
  if (!width || !height || width > UINT16_MAX || height > UINT16_MAX ||
      width > INT_MAX / height || sensitivity > 100)
    return false;
  switch (type) {
  case IMAGE_TYPE_NV12:
  case IMAGE_TYPE_NV21:
  case IMAGE_TYPE_NV16:
  case IMAGE_TYPE_NV61:
  case IMAGE_TYPE_YUV420P:
  case IMAGE_TYPE_YUV422P:
  case IMAGE_TYPE_YV12:
  case IMAGE_TYPE_YV16:
  case IMAGE_TYPE_YUYV422:
  case IMAGE_TYPE_UYVY422:
    break;
  default:
    return false;
  }
  for (int i = 0; i < count; ++i)
    if (!DetectionRect(rects[i], width, height))
      return false;
  return true;
}

RK_S32 RK_MPI_ALGO_MD_CreateChn(ALGO_MD_CHN MdChn,
                                const ALGO_MD_ATTR_S *attr) {
  if (MdChn < 0 || MdChn >= ALGO_MD_MAX_CHN_NUM)
    return -RK_ERR_ALGO_MD_INVALID_CHNID;
  if (!attr || attr->u16RoiCnt > ALGO_MD_ROI_RET_MAX ||
      !ValidDetector(attr->imageType, attr->u32Width, attr->u32Height,
                     attr->u16Sensitivity, attr->stRoiRects, attr->u16RoiCnt))
    return -RK_ERR_ALGO_MD_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_algo_md_mtx);
  auto &channel = g_algo_md_chns[MdChn];
  if (channel.status != CHN_STATUS_CLOSED)
    return -RK_ERR_ALGO_MD_EXIST;
  channel.rkmedia_flow = CreateDetector(
      true, attr->imageType, attr->u32Width, attr->u32Height,
      attr->u16Sensitivity, attr->stRoiRects, attr->u16RoiCnt);
  if (!channel.rkmedia_flow)
    return -RK_ERR_ALGO_MD_BUSY;
  channel.md_attr.u32Width = attr->u32Width;
  channel.md_attr.u32Height = attr->u32Height;
  channel.status = CHN_STATUS_OPEN;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_ALGO_MD_DestroyChn(ALGO_MD_CHN MdChn) {
  if (MdChn < 0 || MdChn >= ALGO_MD_MAX_CHN_NUM)
    return -RK_ERR_ALGO_MD_INVALID_CHNID;
  if (InEvent(RK_ID_ALGO_MD, MdChn))
    return -RK_ERR_ALGO_MD_BUSY;
  // Release the channel lock before joining a worker calling into the C API.
  std::shared_ptr<Flow> retired;
  std::lock_guard<std::mutex> guard(g_algo_md_mtx);
  auto &channel = g_algo_md_chns[MdChn];
  if (channel.status == CHN_STATUS_BIND)
    return -RK_ERR_ALGO_MD_BUSY;
  retired.swap(channel.rkmedia_flow);
  if (retired)
    retired->SetEventCallBack(nullptr, nullptr);
  channel.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_ALGO_MD_SetRegions(ALGO_MD_CHN MdChn, RECT_S *stRoiRects,
                                 RK_S32 regionNum) {
  if (MdChn < 0 || MdChn >= ALGO_MD_MAX_CHN_NUM)
    return -RK_ERR_ALGO_MD_INVALID_CHNID;
  if (!stRoiRects || regionNum <= 0 || regionNum > ALGO_MD_ROI_RET_MAX)
    return -RK_ERR_ALGO_MD_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_algo_md_mtx);
  auto &channel = g_algo_md_chns[MdChn];
  if (channel.status < CHN_STATUS_OPEN || !channel.rkmedia_flow)
    return -RK_ERR_ALGO_MD_INVALID_CHNID;

  std::vector<ImageRect> rects;
  rects.reserve(regionNum);
  for (int i = 0; i < regionNum; ++i) {
    if (!DetectionRect(stRoiRects[i], channel.md_attr.u32Width,
                       channel.md_attr.u32Height))
      return -RK_ERR_ALGO_MD_ILLEGAL_PARAM;
    rects.push_back(ToImageRect(stRoiRects[i]));
  }
  if (video_move_detect_set_rects(channel.rkmedia_flow, rects.data(), regionNum))
    return -RK_ERR_ALGO_MD_ILLEGAL_PARAM;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_ALGO_MD_EnableSwitch(ALGO_MD_CHN MdChn, RK_BOOL bEnable) {
  if (MdChn < 0 || MdChn >= ALGO_MD_MAX_CHN_NUM)
    return -RK_ERR_ALGO_MD_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_algo_md_mtx);
  auto &channel = g_algo_md_chns[MdChn];
  if (channel.status < CHN_STATUS_OPEN || !channel.rkmedia_flow)
    return -RK_ERR_ALGO_MD_INVALID_CHNID;
  return channel.rkmedia_flow->Control(S_MD_ROI_ENABLE, bEnable ? 1 : 0)
             ? -RK_ERR_ALGO_MD_BUSY
             : RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_ALGO_OD_CreateChn(ALGO_OD_CHN OdChn,
                                const ALGO_OD_ATTR_S *attr) {
  if (OdChn < 0 || OdChn >= ALGO_OD_MAX_CHN_NUM)
    return -RK_ERR_ALGO_OD_INVALID_CHNID;
  if (!attr || attr->u16RoiCnt > ALGO_OD_ROI_RET_MAX ||
      !ValidDetector(attr->enImageType, attr->u32Width, attr->u32Height,
                     attr->u16Sensitivity, attr->stRoiRects, attr->u16RoiCnt))
    return -RK_ERR_ALGO_OD_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_algo_od_mtx);
  auto &channel = g_algo_od_chns[OdChn];
  if (channel.status != CHN_STATUS_CLOSED)
    return -RK_ERR_ALGO_OD_EXIST;
  channel.rkmedia_flow = CreateDetector(
      false, attr->enImageType, attr->u32Width, attr->u32Height,
      attr->u16Sensitivity, attr->stRoiRects, attr->u16RoiCnt);
  if (!channel.rkmedia_flow)
    return -RK_ERR_ALGO_OD_BUSY;
  channel.status = CHN_STATUS_OPEN;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_ALGO_OD_DestroyChn(ALGO_OD_CHN OdChn) {
  if (OdChn < 0 || OdChn >= ALGO_OD_MAX_CHN_NUM)
    return -RK_ERR_ALGO_OD_INVALID_CHNID;
  if (InEvent(RK_ID_ALGO_OD, OdChn))
    return -RK_ERR_ALGO_OD_BUSY;
  std::shared_ptr<Flow> retired;
  std::lock_guard<std::mutex> guard(g_algo_od_mtx);
  auto &channel = g_algo_od_chns[OdChn];
  if (channel.status == CHN_STATUS_BIND)
    return -RK_ERR_ALGO_OD_BUSY;
  retired.swap(channel.rkmedia_flow);
  if (retired)
    retired->SetEventCallBack(nullptr, nullptr);
  channel.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_ALGO_OD_EnableSwitch(ALGO_OD_CHN OdChn, RK_BOOL bEnable) {
  if (OdChn < 0 || OdChn >= ALGO_OD_MAX_CHN_NUM)
    return -RK_ERR_ALGO_OD_INVALID_CHNID;
  std::lock_guard<std::mutex> guard(g_algo_od_mtx);
  auto &channel = g_algo_od_chns[OdChn];
  if (channel.status < CHN_STATUS_OPEN || !channel.rkmedia_flow)
    return -RK_ERR_ALGO_OD_INVALID_CHNID;
  return channel.rkmedia_flow->Control(S_OD_ROI_ENABLE, bEnable ? 1 : 0)
             ? -RK_ERR_ALGO_OD_BUSY
             : RK_ERR_SYS_OK;
}

/********************************************************************
 * Rga api
 ********************************************************************/
static bool RgaRectValid(const RGA_INFO_S &r) {
  return r.u32Width && r.u32Height && r.u32HorStride <= INT_MAX &&
         r.u32VirStride <= INT_MAX &&
         uint64_t(r.u32X) + r.u32Width <= (r.u32HorStride ? r.u32HorStride : INT_MAX) &&
         uint64_t(r.u32Y) + r.u32Height <= (r.u32VirStride ? r.u32VirStride : INT_MAX);
}

static ImageRect RgaRect(const RGA_INFO_S &r) {
  return {int(r.u32X), int(r.u32Y), int(r.u32Width), int(r.u32Height)};
}

RK_S32 RK_MPI_RGA_CreateChn(RGA_CHN RgaChn, RGA_ATTR_S *pstRgaAttr) {
  if ((RgaChn < 0) || (RgaChn >= RGA_MAX_CHN_NUM))
    return -RK_ERR_RGA_INVALID_CHNID;

  if (!pstRgaAttr)
    return -RK_ERR_RGA_ILLEGAL_PARAM;

  if (!RgaRectValid(pstRgaAttr->stImgIn) || !RgaRectValid(pstRgaAttr->stImgOut) ||
      !pstRgaAttr->stImgOut.u32HorStride || !pstRgaAttr->stImgOut.u32VirStride ||
      (pstRgaAttr->bEnBufPool && !pstRgaAttr->u16BufPoolCnt))
    return -RK_ERR_RGA_ILLEGAL_PARAM;

  std::string InPixelFmt = ImageTypeToString(pstRgaAttr->stImgIn.imgType);

  RK_U32 u32OutWidth = pstRgaAttr->stImgOut.u32X + pstRgaAttr->stImgOut.u32Width;
  RK_U32 u32OutHeight = pstRgaAttr->stImgOut.u32Y + pstRgaAttr->stImgOut.u32Height;
  RK_U32 u32OutVirWidth = pstRgaAttr->stImgOut.u32HorStride;
  RK_U32 u32OutVirHeight = pstRgaAttr->stImgOut.u32VirStride;
  std::string OutPixelFmt = ImageTypeToString(pstRgaAttr->stImgOut.imgType);
  RK_BOOL bEnableBp = pstRgaAttr->bEnBufPool;
  RK_U16 u16BufPoolCnt = pstRgaAttr->u16BufPoolCnt;
  RK_U16 u16Rotaion = pstRgaAttr->u16Rotaion;
  if ((u16Rotaion != 0) && (u16Rotaion != 90) && (u16Rotaion != 180) &&
      (u16Rotaion != 270)) {
    RKMEDIA_LOGE("%s rotation only support: 0/90/180/270!\n", __func__);
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  }
  RGA_FLIP_E enFlip = pstRgaAttr->enFlip;
  if ((enFlip != RGA_FLIP_H) && (enFlip != RGA_FLIP_V) &&
      (enFlip != RGA_FLIP_HV))
    enFlip = RGA_FLIP_NULL;

  if (InPixelFmt.empty() || OutPixelFmt.empty() ||
      !CalPixFmtSize(StringToPixFmt(OutPixelFmt.c_str()), u32OutVirWidth,
                     u32OutVirHeight, 16))
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_rga_mtx);
  if (g_rga_chns[RgaChn].status != CHN_STATUS_CLOSED) {
    return -RK_ERR_RGA_EXIST;
  }

  std::string flow_name = "filter";
  std::string flow_param = "";
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkrga");
  PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE, InPixelFmt);
  // Set output buffer type.
  PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE, OutPixelFmt);
  // Set output buffer size.
  PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_WIDTH, u32OutWidth);
  PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_HEIGHT, u32OutHeight);
  PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_VIR_WIDTH, u32OutVirWidth);
  PARAM_STRING_APPEND_TO(flow_param, KEY_BUFFER_VIR_HEIGHT, u32OutVirHeight);
  // enable buffer pool?
  if (bEnableBp) {
    PARAM_STRING_APPEND(flow_param, KEY_MEM_TYPE, KEY_MEM_HARDWARE);
    PARAM_STRING_APPEND_TO(flow_param, KEY_MEM_CNT, u16BufPoolCnt);
  }

  std::string filter_param = "";
  std::vector<ImageRect> rect_vect = {RgaRect(pstRgaAttr->stImgIn),
                                      RgaRect(pstRgaAttr->stImgOut)};
  PARAM_STRING_APPEND(filter_param, KEY_BUFFER_RECT,
                      easymedia::TwoImageRectToString(rect_vect).c_str());
  PARAM_STRING_APPEND_TO(filter_param, KEY_BUFFER_ROTATE, u16Rotaion);
  PARAM_STRING_APPEND_TO(filter_param, KEY_BUFFER_FLIP, enFlip);
  flow_param = easymedia::JoinFlowParam(flow_param, 1, filter_param);
  RKMEDIA_LOGD("#Rkrga Filter flow param:\n%s\n", flow_param.c_str());
  g_rga_chns[RgaChn].rkmedia_flow = easymedia::REFLECTOR(
      Flow)::Create<easymedia::Flow>(flow_name.c_str(), flow_param.c_str());
  if (!g_rga_chns[RgaChn].rkmedia_flow) {
    return -RK_ERR_RGA_BUSY;
  }
  auto &channel = g_rga_chns[RgaChn];
  channel.rga_attr = *pstRgaAttr;
  channel.rga_attr.enFlip = enFlip;
  channel.rkmedia_out_cb_status = CHN_OUT_CB_INIT;
  channel.out_cb = nullptr;
  channel.buffer_depth = 2;
  channel.rkmedia_flow->SetOutputCallBack(&g_rga_chns[RgaChn],
                                                     FlowOutputCallback);
  RkmediaChnInitBuffer(&g_rga_chns[RgaChn]);
  g_rga_chns[RgaChn].status = CHN_STATUS_OPEN;
  RKMEDIA_LOGI("%s: Enable RGA[%d], Rect<%d,%d,%d,%d> End...\n", __func__,
               RgaChn, pstRgaAttr->stImgIn.u32X, pstRgaAttr->stImgIn.u32Y,
               pstRgaAttr->stImgIn.u32Width, pstRgaAttr->stImgIn.u32Height);

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_RGA_DestroyChn(RGA_CHN RgaChn) {
  if ((RgaChn < 0) || (RgaChn >= RGA_MAX_CHN_NUM))
    return -RK_ERR_RGA_INVALID_CHNID;

  auto &channel = g_rga_chns[RgaChn];
  if (OutputCallbackScope::Contains(&channel))
    return -RK_ERR_RGA_BUSY;
  std::unique_lock<std::mutex> guard(g_rga_mtx);
  if (channel.status == CHN_STATUS_CLOSED)
    return RK_ERR_SYS_OK;
  if (channel.status != CHN_STATUS_OPEN)
    return -RK_ERR_RGA_BUSY;
  channel.status = CHN_STATUS_STOPPING;
  auto flow = std::move(channel.rkmedia_flow);
  guard.unlock();
  flow->SetOutputCallBack(nullptr, nullptr);
  flow->Control(S_RGA_STOP_LUMA);
  RkmediaChnClearBuffer(&channel);
  guard.lock();
  channel.sends_done.wait(guard, [&] { return !channel.active_sends; });
  guard.unlock();
  flow.reset();
  guard.lock();
  channel.out_cb = nullptr;
  channel.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_RGA_SetChnAttr(RGA_CHN id, const RGA_ATTR_S *attr) {
  if (id < 0 || id >= RGA_MAX_CHN_NUM)
    return -RK_ERR_RGA_INVALID_CHNID;
  if (!attr)
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_rga_mtx);
  auto &ch = g_rga_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_RGA_NOTREADY;

  // Only the two rectangles and rotation are dynamic. Keep the allocation
  // geometry, pixel formats and pool from creation even for a sparse update.
  auto next = ch.rga_attr;
  auto update = [](RGA_INFO_S &to, const RGA_INFO_S &from) {
    to.u32X = from.u32X;
    to.u32Y = from.u32Y;
    to.u32Width = from.u32Width;
    to.u32Height = from.u32Height;
    return RgaRectValid(to);
  };
  if (!update(next.stImgIn, attr->stImgIn) ||
      !update(next.stImgOut, attr->stImgOut))
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  next.u16Rotaion = attr->u16Rotaion;
  RgaConfig cfg = {RgaRect(next.stImgIn), RgaRect(next.stImgOut), next.u16Rotaion};
  if (ch.rkmedia_flow->Control(S_RGA_CFG, &cfg))
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  ch.rga_attr = next;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_RGA_GetChnAttr(RGA_CHN id, RGA_ATTR_S *attr) {
  if (id < 0 || id >= RGA_MAX_CHN_NUM)
    return -RK_ERR_RGA_INVALID_CHNID;
  if (!attr)
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_rga_mtx);
  auto &ch = g_rga_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_RGA_NOTREADY;
  *attr = ch.rga_attr;
  return RK_ERR_SYS_OK;
}

static bool ValidRgaRegion(const OSD_REGION_INFO_S &r, const RGA_INFO_S &image) {
  if (static_cast<unsigned>(r.enRegionId) >= OSD_REGIONS_CNT)
    return false;
  return !r.u8Enable || (r.u32Width && r.u32Height &&
       uint64_t(r.u32PosX) + r.u32Width <= image.u32X + image.u32Width &&
       uint64_t(r.u32PosY) + r.u32Height <= image.u32Y + image.u32Height);
}

RK_S32 RK_MPI_RGA_RGN_SetBitMap(RGA_CHN id, const OSD_REGION_INFO_S *region,
                                const BITMAP_S *bitmap) {
  if (id < 0 || id >= RGA_MAX_CHN_NUM)
    return -RK_ERR_RGA_INVALID_CHNID;
  if (!region)
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_rga_mtx);
  auto &ch = g_rga_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_RGA_NOTREADY;
  if (!ValidRgaRegion(*region, ch.rga_attr.stImgOut))
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  ImageOsd osd = {};
  osd.id = region->enRegionId;
  osd.enable = region->u8Enable;
  if (osd.enable) {
    if (!bitmap || !bitmap->pData || bitmap->enPixelFormat != PIXEL_FORMAT_ARGB_8888 ||
        bitmap->u32Width != region->u32Width || bitmap->u32Height != region->u32Height)
      return -RK_ERR_RGA_ILLEGAL_PARAM;
    osd.x = region->u32PosX;
    osd.y = region->u32PosY;
    osd.w = region->u32Width;
    osd.h = region->u32Height;
    osd.data = bitmap->pData;
    osd.pix_fmt = PIX_FMT_ARGB8888;
  }
  return ch.rkmedia_flow->Control(S_RGA_OSD_INFO, &osd)
             ? -RK_ERR_RGA_ILLEGAL_PARAM : RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_RGA_GetChnRegionLuma(RGA_CHN RgaChn,
                                   const VIDEO_REGION_INFO_S *pstRegionInfo,
                                   RK_U64 *pu64LumaData, RK_S32 s32MilliSec) {
  if ((RgaChn < 0) || (RgaChn >= RGA_MAX_CHN_NUM))
    return -RK_ERR_RGA_INVALID_CHNID;

  if (!pstRegionInfo || !pu64LumaData || !pstRegionInfo->pstRegion ||
      !pstRegionInfo->u32RegionNum || pstRegionInfo->u32RegionNum > REGION_LUMA_MAX)
    return -RK_ERR_RGA_ILLEGAL_PARAM;

  // Sending the next frame needs the same channel mutex. Keep only a
  // reference to the flow while waiting for the result.
  std::shared_ptr<easymedia::Flow> flow;
  {
    std::lock_guard<std::mutex> lock(g_rga_mtx);
    if (g_rga_chns[RgaChn].status < CHN_STATUS_OPEN)
      return -RK_ERR_RGA_NOTREADY;
    const auto &image = g_rga_chns[RgaChn].rga_attr.stImgOut;
    switch (image.imgType) {
    case IMAGE_TYPE_NV12:
    case IMAGE_TYPE_NV21:
    case IMAGE_TYPE_NV16:
    case IMAGE_TYPE_NV61:
    case IMAGE_TYPE_YUV420P:
    case IMAGE_TYPE_YUV422P:
    case IMAGE_TYPE_YUYV422:
    case IMAGE_TYPE_UYVY422:
      break;
    default:
      return -RK_ERR_RGA_ILLEGAL_PARAM;
    }
    for (RK_U32 i = 0; i < pstRegionInfo->u32RegionNum; ++i) {
      const auto &rect = pstRegionInfo->pstRegion[i];
      if (rect.s32X < 0 || rect.s32Y < 0 || !rect.u32Width || !rect.u32Height ||
          uint64_t(rect.s32X) + rect.u32Width > image.u32X + image.u32Width ||
          uint64_t(rect.s32Y) + rect.u32Height > image.u32Y + image.u32Height)
        return -RK_ERR_RGA_ILLEGAL_PARAM;
    }
    flow = g_rga_chns[RgaChn].rkmedia_flow;
  }
  if (!flow)
    return -RK_ERR_RGA_NOTREADY;

  ImageRegionLuma region_luma;
  memset(&region_luma, 0, sizeof(ImageRegionLuma));
  region_luma.region_num = pstRegionInfo->u32RegionNum;
  region_luma.ms = s32MilliSec;
  for (RK_U32 i = 0; i < region_luma.region_num; i++) {
    region_luma.region[i].x = pstRegionInfo->pstRegion[i].s32X;
    region_luma.region[i].y = pstRegionInfo->pstRegion[i].s32Y;
    region_luma.region[i].w = pstRegionInfo->pstRegion[i].u32Width;
    region_luma.region[i].h = pstRegionInfo->pstRegion[i].u32Height;
  }
  if (flow->Control(G_RGA_REGION_LUMA, &region_luma))
    return -RK_ERR_RGA_ILLEGAL_PARAM;

  memcpy(pu64LumaData, region_luma.luma_data,
         sizeof(RK_U64) * region_luma.region_num);
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_RGA_RGN_SetCover(RGA_CHN id, const OSD_REGION_INFO_S *region,
                               const COVER_INFO_S *cover) {
  if (id < 0 || id >= RGA_MAX_CHN_NUM)
    return -RK_ERR_RGA_INVALID_CHNID;
  if (!region)
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  std::lock_guard<std::mutex> guard(g_rga_mtx);
  auto &ch = g_rga_chns[id];
  if (ch.status < CHN_STATUS_OPEN || !ch.rkmedia_flow)
    return -RK_ERR_RGA_NOTREADY;
  if (!ValidRgaRegion(*region, ch.rga_attr.stImgOut))
    return -RK_ERR_RGA_ILLEGAL_PARAM;
  ImageBorder line = {};
  line.id = region->enRegionId;
  line.enable = region->u8Enable;
  if (line.enable) {
    if (!cover || cover->enPixelFormat != PIXEL_FORMAT_ARGB_8888)
      return -RK_ERR_RGA_ILLEGAL_PARAM;
    line.x = region->u32PosX;
    line.y = region->u32PosY;
    line.w = region->u32Width;
    line.h = region->u32Height;
    line.color = cover->u32Color;
  }
  return ch.rkmedia_flow->Control(S_RGA_LINE_INFO, &line)
             ? -RK_ERR_RGA_ILLEGAL_PARAM : RK_ERR_SYS_OK;
}

/********************************************************************
 * ADEC api
 ********************************************************************/
RK_S32 RK_MPI_ADEC_CreateChn(ADEC_CHN AdecChn, const ADEC_CHN_ATTR_S *pstAttr) {
  if ((AdecChn < 0) || (AdecChn >= ADEC_MAX_CHN_NUM))
    return -RK_ERR_ADEC_INVALID_CHNID;

  if (!pstAttr)
    return -RK_ERR_SYS_NOT_PERM;
  std::lock_guard<std::mutex> guard(g_adec_mtx);
  auto &channel = g_adec_chns[AdecChn];

  if (channel.status != CHN_STATUS_CLOSED)
    return -RK_ERR_ADEC_BUSY;

  RK_U32 channels = 0;
  RK_U32 sample_rate = 0;
  CODEC_TYPE_E codec_type = pstAttr->enCodecType;
  switch (codec_type) {
  case RK_CODEC_TYPE_AAC:
    break;
  case RK_CODEC_TYPE_MP2:
    break;
  case RK_CODEC_TYPE_G711A:
    channels = pstAttr->stAdecG711A.u32Channels;
    sample_rate = pstAttr->stAdecG711A.u32SampleRate;
    break;
  case RK_CODEC_TYPE_G711U:
    channels = pstAttr->stAdecG711U.u32Channels;
    sample_rate = pstAttr->stAdecG711U.u32SampleRate;
    break;
  case RK_CODEC_TYPE_G726:
    break;
  default:
    return -RK_ERR_ADEC_CODEC_NOT_SUPPORT;
  }

  std::string flow_param;
  std::string dec_param;

  PARAM_STRING_APPEND(flow_param, KEY_NAME, "ffmpeg_aud");

  PARAM_STRING_APPEND(dec_param, KEY_INPUTDATATYPE, CodecToString(codec_type));
  PARAM_STRING_APPEND_TO(dec_param, KEY_CHANNELS, channels);
  PARAM_STRING_APPEND_TO(dec_param, KEY_SAMPLE_RATE, sample_rate);

  flow_param = easymedia::JoinFlowParam(flow_param, 1, dec_param);
  channel.rkmedia_flow = easymedia::REFLECTOR(
      Flow)::Create<easymedia::Flow>("audio_dec", flow_param.c_str());
  if (!channel.rkmedia_flow)
    return -RK_ERR_ADEC_BUSY;
  channel.adec_attr.attr = *pstAttr;
  RkmediaChnInitBuffer(&channel);
  channel.rkmedia_flow->SetOutputCallBack(&channel, FlowOutputCallback);
  channel.status = CHN_STATUS_OPEN;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_ADEC_DestroyChn(ADEC_CHN AdecChn) {
  if ((AdecChn < 0) || (AdecChn >= ADEC_MAX_CHN_NUM))
    return -RK_ERR_ADEC_INVALID_CHNID;

  std::lock_guard<std::mutex> guard(g_adec_mtx);
  auto &channel = g_adec_chns[AdecChn];
  if (channel.status == CHN_STATUS_BIND) {
    return -RK_ERR_ADEC_BUSY;
  }

  channel.rkmedia_flow.reset();
  channel.out_cb = nullptr;
  RkmediaChnClearBuffer(&channel);
  channel.status = CHN_STATUS_CLOSED;

  return RK_ERR_SYS_OK;
}

/********************************************************************
 * VO api
 ********************************************************************/
static bool ValidVoRect(const RECT_S &r) {
  if (!r.u32Width && !r.u32Height)
    return !r.s32X && !r.s32Y;
  return r.u32Width && r.u32Height &&
         r.u32Width <= INT_MAX && r.u32Height <= INT_MAX &&
         int64_t(r.s32X) + r.u32Width <= INT_MAX &&
         int64_t(r.s32Y) + r.u32Height <= INT_MAX;
}

RK_S32 RK_MPI_VO_CreateChn(VO_CHN VoChn, const VO_CHN_ATTR_S *pstAttr) {
  int ret = RK_ERR_SYS_OK;
  const RK_CHAR *pcPlaneType = NULL;

  if ((VoChn < 0) || (VoChn >= VO_MAX_CHN_NUM))
    return -RK_ERR_VO_INVALID_CHNID;

  if (!pstAttr || !ValidVoRect(pstAttr->stImgRect) ||
      !ValidVoRect(pstAttr->stDispRect))
    return -RK_ERR_VO_ILLEGAL_PARAM;

  switch (pstAttr->emPlaneType) {
  case VO_PLANE_PRIMARY:
    pcPlaneType = "Primary";
    break;
  case VO_PLANE_OVERLAY:
    pcPlaneType = "Overlay";
    break;
  case VO_PLANE_CURSOR:
    pcPlaneType = "Cursor";
    break;
  default:
    break;
  }

  if (!pcPlaneType)
    return -RK_ERR_VO_ILLEGAL_PARAM;

  g_vo_mtx.lock();
  if (g_vo_chns[VoChn].status != CHN_STATUS_CLOSED) {
    g_vo_mtx.unlock();
    return -RK_ERR_VO_EXIST;
  }

  RKMEDIA_LOGI("%s: Enable VO[%d] Start...\n", __func__, VoChn);

  std::string flow_name = "output_stream";
  std::string flow_param = "";
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "drm_output_stream");

  std::string stream_param = "";
  if (!pstAttr->pcDevNode) {
    RKMEDIA_LOGW("VO: use default DevNode:/dev/dri/card0\n");
    PARAM_STRING_APPEND(stream_param, KEY_DEVICE, "/dev/dri/card0");
  } else {
    PARAM_STRING_APPEND(stream_param, KEY_DEVICE, pstAttr->pcDevNode);
  }
  if (pstAttr->u16ConIdx)
    PARAM_STRING_APPEND_TO(stream_param, "connector_id", pstAttr->u16ConIdx);
  if (pstAttr->u16EncIdx)
    PARAM_STRING_APPEND_TO(stream_param, "encoder_id", pstAttr->u16EncIdx);
  if (pstAttr->u16CrtcIdx)
    PARAM_STRING_APPEND_TO(stream_param, "crtc_id", pstAttr->u16CrtcIdx);
  if (pstAttr->u32Width)
    PARAM_STRING_APPEND_TO(stream_param, "width", pstAttr->u32Width);
  if (pstAttr->u32Height)
    PARAM_STRING_APPEND_TO(stream_param, "height", pstAttr->u32Height);
  PARAM_STRING_APPEND_TO(stream_param, "framerate", pstAttr->u16Fps);
  PARAM_STRING_APPEND(stream_param, "plane_type", pcPlaneType);
  PARAM_STRING_APPEND_TO(stream_param, "ZPOS", pstAttr->u16Zpos);
  PARAM_STRING_APPEND(stream_param, KEY_OUTPUTDATATYPE,
                      ImageTypeToString(pstAttr->enImgType));
  flow_param = easymedia::JoinFlowParam(flow_param, 1, stream_param);
  RKMEDIA_LOGD("#DrmDisplay flow params:\n%s\n", flow_param.c_str());
  g_vo_chns[VoChn].rkmedia_flow = easymedia::REFLECTOR(
      Flow)::Create<easymedia::Flow>(flow_name.c_str(), flow_param.c_str());
  if (!g_vo_chns[VoChn].rkmedia_flow) {
    g_vo_mtx.unlock();
    return -RK_ERR_VO_BUSY;
  }

  if (pstAttr->stDispRect.s32X || pstAttr->stDispRect.s32Y ||
      pstAttr->stDispRect.u32Width || pstAttr->stDispRect.u32Height) {
    ImageRect PlaneRect = {pstAttr->stDispRect.s32X, pstAttr->stDispRect.s32Y,
                           (int)pstAttr->stDispRect.u32Width,
                           (int)pstAttr->stDispRect.u32Height};
    if (g_vo_chns[VoChn].rkmedia_flow->Control(S_DESTINATION_RECT,
                                               &PlaneRect)) {
      g_vo_chns[VoChn].rkmedia_flow.reset();
      g_vo_mtx.unlock();
      return -RK_ERR_VO_ILLEGAL_PARAM;
    }
  }

  if (pstAttr->stImgRect.s32X || pstAttr->stImgRect.s32Y ||
      pstAttr->stImgRect.u32Width || pstAttr->stImgRect.u32Height) {
    ImageRect ImgRect = {pstAttr->stImgRect.s32X, pstAttr->stImgRect.s32Y,
                         (int)pstAttr->stImgRect.u32Width,
                         (int)pstAttr->stImgRect.u32Height};
    if (g_vo_chns[VoChn].rkmedia_flow->Control(S_SOURCE_RECT, &ImgRect)) {
      g_vo_chns[VoChn].rkmedia_flow.reset();
      g_vo_mtx.unlock();
      return -RK_ERR_VO_ILLEGAL_PARAM;
    }
  }

  auto &channel = g_vo_chns[VoChn];
  channel.vo_attr = *pstAttr;
  if (pstAttr->pcDevNode) {
    channel.device_node = pstAttr->pcDevNode;
    channel.vo_attr.pcDevNode = channel.device_node.c_str();
  }
  ImageInfo ImageInfoFinal = {};
  memset(&ImageInfoFinal, 0, sizeof(ImageInfoFinal));
  if (channel.rkmedia_flow->Control(G_PLANE_IMAGE_INFO, &ImageInfoFinal) ||
      ImageInfoFinal.width <= 0 || ImageInfoFinal.height <= 0) {
    channel.rkmedia_flow.reset();
    g_vo_mtx.unlock();
    return -RK_ERR_VO_ILLEGAL_PARAM;
  }
  g_vo_chns[VoChn].vo_attr.u32Width = ImageInfoFinal.width;
  g_vo_chns[VoChn].vo_attr.u32Height = ImageInfoFinal.height;
  ImageRect ImageRectTotal[2];
  memset(&ImageRectTotal, 0, 2 * sizeof(ImageRect));
  if (channel.rkmedia_flow->Control(G_SRC_DST_RECT, ImageRectTotal)) {
    channel.rkmedia_flow.reset();
    g_vo_mtx.unlock();
    return -RK_ERR_VO_ILLEGAL_PARAM;
  }
  g_vo_chns[VoChn].vo_attr.stImgRect.s32X = ImageRectTotal[0].x;
  g_vo_chns[VoChn].vo_attr.stImgRect.s32Y = ImageRectTotal[0].y;
  g_vo_chns[VoChn].vo_attr.stImgRect.u32Width = (RK_U32)ImageRectTotal[0].w;
  g_vo_chns[VoChn].vo_attr.stImgRect.u32Height = (RK_U32)ImageRectTotal[0].h;
  g_vo_chns[VoChn].vo_attr.stDispRect.s32X = ImageRectTotal[1].x;
  g_vo_chns[VoChn].vo_attr.stDispRect.s32Y = ImageRectTotal[1].y;
  g_vo_chns[VoChn].vo_attr.stDispRect.u32Width = (RK_U32)ImageRectTotal[1].w;
  g_vo_chns[VoChn].vo_attr.stDispRect.u32Height = (RK_U32)ImageRectTotal[1].h;

  g_vo_chns[VoChn].status = CHN_STATUS_OPEN;
  g_vo_mtx.unlock();
  RKMEDIA_LOGI("%s: Enable VO[%d] End!\n", __func__, VoChn);

  return ret;
}

RK_S32 RK_MPI_VO_SetChnAttr(VO_CHN VoChn, const VO_CHN_ATTR_S *pstAttr) {
  if ((VoChn < 0) || (VoChn >= VO_MAX_CHN_NUM))
    return -RK_ERR_VO_INVALID_CHNID;

  if (!pstAttr || !ValidVoRect(pstAttr->stImgRect) ||
      !ValidVoRect(pstAttr->stDispRect))
    return -RK_ERR_VO_ILLEGAL_PARAM;

  g_vo_mtx.lock();
  if (g_vo_chns[VoChn].status < CHN_STATUS_OPEN) {
    g_vo_mtx.unlock();
    return -RK_ERR_VO_NOTREADY;
  }

  if (!g_vo_chns[VoChn].rkmedia_flow) {
    g_vo_mtx.unlock();
    return -RK_ERR_VO_BUSY;
  }
  ImageRect ImageRectTotal[2];
  ImageRectTotal[0].x = pstAttr->stImgRect.s32X;
  ImageRectTotal[0].y = pstAttr->stImgRect.s32Y;
  ImageRectTotal[0].w = (int)pstAttr->stImgRect.u32Width;
  ImageRectTotal[0].h = (int)pstAttr->stImgRect.u32Height;
  ImageRectTotal[1].x = pstAttr->stDispRect.s32X;
  ImageRectTotal[1].y = pstAttr->stDispRect.s32Y;
  ImageRectTotal[1].w = (int)pstAttr->stDispRect.u32Width;
  ImageRectTotal[1].h = (int)pstAttr->stDispRect.u32Height;
  int ret =
      g_vo_chns[VoChn].rkmedia_flow->Control(S_SRC_DST_RECT, ImageRectTotal);
  if (ret) {
    g_vo_mtx.unlock();
    return -RK_ERR_VO_ILLEGAL_PARAM;
  }

  g_vo_chns[VoChn].vo_attr.stImgRect.s32X = ImageRectTotal[0].x;
  g_vo_chns[VoChn].vo_attr.stImgRect.s32Y = ImageRectTotal[0].y;
  g_vo_chns[VoChn].vo_attr.stImgRect.u32Width = (RK_U32)ImageRectTotal[0].w;
  g_vo_chns[VoChn].vo_attr.stImgRect.u32Height = (RK_U32)ImageRectTotal[0].h;
  g_vo_chns[VoChn].vo_attr.stDispRect.s32X = ImageRectTotal[1].x;
  g_vo_chns[VoChn].vo_attr.stDispRect.s32Y = ImageRectTotal[1].y;
  g_vo_chns[VoChn].vo_attr.stDispRect.u32Width = (RK_U32)ImageRectTotal[1].w;
  g_vo_chns[VoChn].vo_attr.stDispRect.u32Height = (RK_U32)ImageRectTotal[1].h;
  g_vo_mtx.unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VO_GetChnAttr(VO_CHN VoChn, VO_CHN_ATTR_S *pstAttr) {
  if ((VoChn < 0) || (VoChn >= VO_MAX_CHN_NUM))
    return -RK_ERR_VO_INVALID_CHNID;

  if (!pstAttr)
    return -RK_ERR_VO_ILLEGAL_PARAM;

  g_vo_mtx.lock();
  if (g_vo_chns[VoChn].status < CHN_STATUS_OPEN) {
    g_vo_mtx.unlock();
    return -RK_ERR_VO_NOTREADY;
  }

  memcpy(pstAttr, &g_vo_chns[VoChn].vo_attr, sizeof(VO_CHN_ATTR_S));
  g_vo_mtx.unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VO_DestroyChn(VO_CHN VoChn) {
  if ((VoChn < 0) || (VoChn >= VO_MAX_CHN_NUM))
    return -RK_ERR_VO_INVALID_CHNID;

  g_vo_mtx.lock();
  if (g_vo_chns[VoChn].status == CHN_STATUS_BIND) {
    g_vo_mtx.unlock();
    return -RK_ERR_VO_BUSY;
  }

  g_vo_chns[VoChn].rkmedia_flow.reset();
  g_vo_chns[VoChn].status = CHN_STATUS_CLOSED;
  g_vo_mtx.unlock();

  return RK_ERR_SYS_OK;
}

/********************************************************************
 * VDEC api
 ********************************************************************/
static RK_S32 ParaseSplitAttr(VIDEO_MODE_E enVideoMode) {
  RK_S32 split = 0;

  switch (enVideoMode) {
  case VIDEO_MODE_STREAM:
    split = 1;
    break;
  case VIDEO_MODE_FRAME:
    split = 0;
    break;
  case VIDEO_MODE_COMPAT:
  default:
    split = -1;
  }

  return split;
}

RK_S32 RK_MPI_VDEC_CreateChn(VDEC_CHN VdChn, const VDEC_CHN_ATTR_S *pstAttr) {
  if ((VdChn < 0) || (VdChn >= VDEC_MAX_CHN_NUM))
    return -RK_ERR_VDEC_INVALID_CHNID;

  if (!pstAttr)
    return -RK_ERR_VDEC_ILLEGAL_PARAM;

  std::string flow_name;
  std::string flow_param;
  std::shared_ptr<easymedia::Flow> video_decoder_flow;

  int split = 0;
  int timeout = 0;
  flow_name = "video_dec";
  flow_param = "";
  if (pstAttr->enDecodecMode == VIDEO_DECODEC_HADRWARE) {
    PARAM_STRING_APPEND(flow_param, KEY_NAME, "rkmpp");
  } else if (pstAttr->enDecodecMode == VIDEO_DECODEC_SOFTWARE) {
    PARAM_STRING_APPEND(flow_param, KEY_NAME, "ffmpeg_vid");
    PARAM_STRING_APPEND(flow_param, KEK_THREAD_SYNC_MODEL, KEY_SYNC);
  } else {
    return -RK_ERR_VDEC_ILLEGAL_PARAM;
  }

  switch (pstAttr->enCodecType) {
  case RK_CODEC_TYPE_H264:
  case RK_CODEC_TYPE_H265:
    split = ParaseSplitAttr(pstAttr->enMode);
    break;
  case RK_CODEC_TYPE_JPEG:
  case RK_CODEC_TYPE_MJPEG:
    if (pstAttr->enMode == VIDEO_MODE_STREAM) {
      RKMEDIA_LOGE("JPEG/MJPEG only support VIDEO_MODE_FRAME!\n");
      return -RK_ERR_VDEC_ILLEGAL_PARAM;
    }
    split = ParaseSplitAttr(pstAttr->enMode);
    break;
  default:
    RKMEDIA_LOGE("Not support CodecType:%d!\n", pstAttr->enCodecType);
    return -RK_ERR_VDEC_ILLEGAL_PARAM;
  }

  if (split < 0) {
    RKMEDIA_LOGE("Not support split mode:%d!\n", pstAttr->enMode);
    return -RK_ERR_VDEC_ILLEGAL_PARAM;
  } else if (split == 0) {
    timeout = -1;
  }

  PARAM_STRING_APPEND(flow_param, KEY_INPUTDATATYPE,
                      CodecToString(pstAttr->enCodecType));
  // PARAM_STRING_APPEND(flow_param, KEY_OUTPUTDATATYPE,
  //                    ImageTypeToString(pstAttr->enImageType));
  std::string dec_param = "";
  PARAM_STRING_APPEND(dec_param, KEY_INPUTDATATYPE,
                      CodecToString(pstAttr->enCodecType));

  PARAM_STRING_APPEND_TO(dec_param, KEY_MPP_SPLIT_MODE, split);
  PARAM_STRING_APPEND_TO(dec_param, KEY_OUTPUT_TIMEOUT, timeout);

  g_vdec_mtx.lock();
  if (g_vdec_chns[VdChn].status != CHN_STATUS_CLOSED) {
    g_vdec_mtx.unlock();
    return -RK_ERR_VDEC_EXIST;
  }
  RKMEDIA_LOGI("%s: Enable VDEC[%d] Start...\n", __func__, VdChn);
  memcpy(&g_vdec_chns[VdChn].vdec_attr.attr, pstAttr, sizeof(VDEC_CHN_ATTR_S));

  flow_param = easymedia::JoinFlowParam(flow_param, 1, dec_param);
  RKMEDIA_LOGD("#VDEC: flow param:\n%s\n", flow_param.c_str());
  video_decoder_flow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      flow_name.c_str(), flow_param.c_str());
  if (!video_decoder_flow) {
    RKMEDIA_LOGE("[%s]: Create flow %s failed\n", __func__, flow_name.c_str());
    g_vdec_mtx.unlock();
    return -RK_ERR_VDEC_ILLEGAL_PARAM;
  }
  g_vdec_chns[VdChn].rkmedia_flow = video_decoder_flow;
  RkmediaChnInitBuffer(&g_vdec_chns[VdChn]);
  g_vdec_chns[VdChn].status = CHN_STATUS_OPEN;
  g_vdec_chns[VdChn].rkmedia_flow->SetOutputCallBack(&g_vdec_chns[VdChn],
                                                     FlowOutputCallback);
  g_vdec_mtx.unlock();
  RKMEDIA_LOGI("%s: Enable VDEC[%d] End!\n", __func__, VdChn);
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VDEC_DestroyChn(VDEC_CHN VdChn) {
  if ((VdChn < 0) || (VdChn >= VDEC_MAX_CHN_NUM))
    return -RK_ERR_VDEC_INVALID_CHNID;

  g_vdec_mtx.lock();
  if (g_vdec_chns[VdChn].status == CHN_STATUS_BIND) {
    g_vdec_mtx.unlock();
    return -RK_ERR_VDEC_BUSY;
  }

  g_vdec_chns[VdChn].rkmedia_flow.reset();
  RkmediaChnClearBuffer(&g_vdec_chns[VdChn]);
  g_vdec_chns[VdChn].status = CHN_STATUS_CLOSED;
  g_vdec_mtx.unlock();

  return RK_ERR_SYS_OK;
}

/********************************************************************
 * VMIX api
 ********************************************************************/
static bool MixerRectValid(const RECT_S &r, RK_U32 width, RK_U32 height) {
  return r.s32X >= 0 && r.s32Y >= 0 && r.u32Width && r.u32Height &&
         uint64_t(r.s32X) + r.u32Width <= width &&
         uint64_t(r.s32Y) + r.u32Height <= height;
}

RK_S32 RK_MPI_VMIX_CreateDev(VMIX_DEV VmDev, VMIX_DEV_INFO_S *pstDevInfo) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if (!pstDevInfo || !pstDevInfo->u16ChnCnt ||
      pstDevInfo->u16ChnCnt > VMIX_MAX_CHN_NUM)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;

  const auto &info = *pstDevInfo;
  if (!info.u16Fps || (info.bEnBufPool && !info.u16BufPoolCnt) ||
      info.u32ImgWidth > INT_MAX || info.u32ImgHeight > INT_MAX ||
      !CalPixFmtSize(StringToPixFmt(ImageTypeToString(info.enImgType).c_str()),
                     info.u32ImgWidth, info.u32ImgHeight, 16))
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  for (int i = 0; i < info.u16ChnCnt; ++i) {
    const auto &channel = info.stChnInfo[i];
    if (!MixerRectValid(channel.stInRect, INT_MAX, INT_MAX) ||
        !MixerRectValid(channel.stOutRect, info.u32ImgWidth, info.u32ImgHeight))
      return -RK_ERR_VMIX_ILLEGAL_PARAM;
  }
  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  if (dev.bInit)
    return -RK_ERR_VMIX_EXIST;

  // Create N-In and 1-Out filter flow.
  std::string param;
  PARAM_STRING_APPEND(param, KEY_NAME, "rkrga");
  // ASYNC ATOMIC type.
  PARAM_STRING_APPEND(param, KEK_THREAD_SYNC_MODEL, KEY_ASYNCATOMIC);
  PARAM_STRING_APPEND_TO(param, KEY_FPS, pstDevInfo->u16Fps);
  // Output fmt cfg
  PARAM_STRING_APPEND(param, KEY_OUTPUTDATATYPE,
                      ImageTypeToString(pstDevInfo->enImgType));
  PARAM_STRING_APPEND(param, KEY_INPUTDATATYPE,
                      ImageTypeToString(pstDevInfo->enImgType));
  PARAM_STRING_APPEND_TO(param, KEY_BUFFER_WIDTH, pstDevInfo->u32ImgWidth);
  PARAM_STRING_APPEND_TO(param, KEY_BUFFER_HEIGHT, pstDevInfo->u32ImgHeight);
  PARAM_STRING_APPEND_TO(param, KEY_BUFFER_VIR_WIDTH, pstDevInfo->u32ImgWidth);
  PARAM_STRING_APPEND_TO(param, KEY_BUFFER_VIR_HEIGHT,
                         pstDevInfo->u32ImgHeight);

  RK_BOOL bEnableBp = pstDevInfo->bEnBufPool;
  RK_U16 u16BufPoolCnt = pstDevInfo->u16BufPoolCnt;

  if (bEnableBp) {
    PARAM_STRING_APPEND(param, KEY_MEM_TYPE, KEY_MEM_HARDWARE);
    PARAM_STRING_APPEND_TO(param, KEY_MEM_CNT, u16BufPoolCnt);
  }

  for (RK_U16 i = 0; i < pstDevInfo->u16ChnCnt; i++) {
    char rect_str[128] = {0};
    snprintf(rect_str, sizeof(rect_str), "(%d,%d,%u,%u)->(%d,%d,%u,%u)",
             pstDevInfo->stChnInfo[i].stInRect.s32X,
             pstDevInfo->stChnInfo[i].stInRect.s32Y,
             pstDevInfo->stChnInfo[i].stInRect.u32Width,
             pstDevInfo->stChnInfo[i].stInRect.u32Height,
             pstDevInfo->stChnInfo[i].stOutRect.s32X,
             pstDevInfo->stChnInfo[i].stOutRect.s32Y,
             pstDevInfo->stChnInfo[i].stOutRect.u32Width,
             pstDevInfo->stChnInfo[i].stOutRect.u32Height);
    param.append(" ");
    PARAM_STRING_APPEND(param, KEY_BUFFER_RECT, rect_str);
  }
  RKMEDIA_LOGD("VMIX Flow: %s\n", param.c_str());
  dev.rkmedia_flow = FlowReflector::Create<Flow>("filter", param.c_str());
  if (!dev.rkmedia_flow)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  dev.width = info.u32ImgWidth;
  dev.height = info.u32ImgHeight;
  dev.u16Fps = info.u16Fps;
  dev.u16ChnCnt = info.u16ChnCnt;
  dev.u16RefCnt = 0;
  for (int i = 0; i < dev.u16ChnCnt; ++i) {
    dev.stSrcRect[i] = info.stChnInfo[i].stInRect;
    dev.stDstRect[i] = info.stChnInfo[i].stOutRect;
  }
  dev.bInit = RK_TRUE;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VMIX_DestroyDev(VMIX_DEV VmDev) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  auto &dev = g_vmix_dev[VmDev];
  std::unique_lock<std::mutex> guard(dev.VmMtx);
  if (!dev.bInit)
    return -RK_ERR_VMIX_NOTREADY;
  if (dev.u16RefCnt)
    return -RK_ERR_VMIX_BUSY;
  auto flow = std::move(dev.rkmedia_flow);
  dev.bInit = RK_FALSE;
  dev.u16ChnCnt = 0;
  guard.unlock();
  flow->Control(S_RGA_STOP_LUMA);
  flow.reset();
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VMIX_EnableChn(VMIX_DEV VmDev, VMIX_CHN VmChn) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if ((VmChn < 0) || (VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  if (!dev.bInit)
    return -RK_ERR_VMIX_NOTREADY;
  if (VmChn >= dev.u16ChnCnt)
    return -RK_ERR_VMIX_INVALID_CHNID;
  auto &ch = dev.VmChns[VmChn];
  if (ch.status != CHN_STATUS_CLOSED)
    return -RK_ERR_VMIX_BUSY;
  ch.rkmedia_flow = dev.rkmedia_flow;
  ch.rkmedia_out_cb_status = CHN_OUT_CB_INIT;
  ch.buffer_depth = 2;
  ++dev.u16RefCnt;
  ch.status = CHN_STATUS_OPEN;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VMIX_DisableChn(VMIX_DEV VmDev, VMIX_CHN VmChn) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if ((VmChn < 0) || (VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  auto &ch = dev.VmChns[VmChn];
  if (ch.status == CHN_STATUS_CLOSED)
    return RK_ERR_SYS_OK;
  if (ch.status != CHN_STATUS_OPEN)
    return -RK_ERR_VMIX_BUSY;

  // A mixer retains the last frame in each input. Retire only this slot.
  ch.status = CHN_STATUS_STOPPING;
  ch.rkmedia_flow->Control(kMixerCancelLuma, &VmChn);
  std::shared_ptr<MediaBuffer> empty;
  ch.rkmedia_flow->SendInput(empty, VmChn);
  if (VmChn == 0) {
    ch.rkmedia_flow->SetOutputCallBack(nullptr, nullptr);
    RkmediaChnClearBuffer(&ch);
  }
  ch.rkmedia_flow.reset();
  --dev.u16RefCnt;
  ch.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VMIX_SetLineInfo(VMIX_DEV VmDev, VMIX_CHN VmChn,
                               VMIX_LINE_INFO_S VmLine) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if ((VmChn < 0) || (VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  if (dev.VmChns[VmChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VMIX_NOTOPEN;
  if (VmLine.u32LineCnt > VMIX_MAX_LINE_NUM)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  for (RK_U32 i = 0; i < VmLine.u32LineCnt; ++i)
    if (VmLine.u8Enable[i] &&
        !MixerRectValid(VmLine.stLines[i], dev.width, dev.height))
      return -RK_ERR_VMIX_ILLEGAL_PARAM;
  for (RK_U32 i = 0; i < VmLine.u32LineCnt; ++i) {
    ImageBorder line = {};
    line.id = i;
    line.enable = VmLine.u8Enable[i];
    line.priv = VmChn;
    if (line.enable) {
      line.x = VmLine.stLines[i].s32X;
      line.y = VmLine.stLines[i].s32Y;
      line.w = VmLine.stLines[i].u32Width;
      line.h = VmLine.stLines[i].u32Height;
      line.color = VmLine.u32Color;
    }
    if (dev.rkmedia_flow->Control(S_RGA_LINE_INFO, &line))
      return -RK_ERR_VMIX_ILLEGAL_PARAM;
  }
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_MUXER_EnableChn(MUXER_CHN VmChn, MUXER_CHN_ATTR_S *pstAttr) {
  if ((VmChn < 0) || (VmChn >= MUXER_MAX_CHN_NUM))
    return -RK_ERR_MUXER_INVALID_CHNID;

  if (!pstAttr)
    return -RK_ERR_MUXER_ILLEGAL_PARAM;

  std::string MuxerParamStr = "";
  PARAM_STRING_APPEND(MuxerParamStr, KEY_NAME, "muxer_flow");
  PARAM_STRING_APPEND(MuxerParamStr, KEY_ENABLE_STREAMING, "false");
  if (pstAttr->enMode == MUXER_MODE_SINGLE) {
    if (!pstAttr->pcOutputFile || !pstAttr->pcOutputFile[0])
      return -RK_ERR_MUXER_ILLEGAL_PARAM;
    RKMEDIA_LOGD("[%s]: muxer mode: single!\n", __func__);
    PARAM_STRING_APPEND(MuxerParamStr, KEY_PATH, pstAttr->pcOutputFile);
  } else if (pstAttr->enMode == MUXER_MODE_AUTOSPLIT) {
    RKMEDIA_LOGD("[%s]: muxer mode: auto split!\n", __func__);
    /**********************************************************
     * SPLIT TYPE: TIME/SIZE
     * ********************************************************/
    if (pstAttr->stSplitAttr.enSplitType == MUXER_SPLIT_TYPE_TIME) {
      RKMEDIA_LOGD("[%s]: auto split with [time] type.\n", __func__);
      PARAM_STRING_APPEND_TO(MuxerParamStr, KEY_FILE_DURATION,
                             pstAttr->stSplitAttr.u32TimeLenSec);
    } else if (pstAttr->stSplitAttr.enSplitType == MUXER_SPLIT_TYPE_SIZE) {
      RKMEDIA_LOGE("[%s]: auto split with [size] type: not support yet!\n",
                   __func__);
      return -RK_ERR_MUXER_ILLEGAL_PARAM;
    } else {
      RKMEDIA_LOGE("[%s]: invalid auto split type(%d)!\n", __func__,
                   pstAttr->stSplitAttr.enSplitType);
      return -RK_ERR_MUXER_ILLEGAL_PARAM;
    }
    /**********************************************************
     * SPLIT NAME TYPE: AUTO/CALLBACK
     * ********************************************************/
    if (pstAttr->stSplitAttr.enSplitNameType == MUXER_SPLIT_NAME_TYPE_AUTO) {
      if (!pstAttr->stSplitAttr.stNameAutoAttr.pcBaseDir ||
          !pstAttr->stSplitAttr.stNameAutoAttr.pcBaseDir[0])
        return -RK_ERR_MUXER_ILLEGAL_PARAM;
      RKMEDIA_LOGD("[%s]: auto split with [name auto] type.\n", __func__);
      PARAM_STRING_APPEND(MuxerParamStr, KEY_PATH,
                          pstAttr->stSplitAttr.stNameAutoAttr.pcBaseDir);
      PARAM_STRING_APPEND_TO(MuxerParamStr, KEY_FILE_INDEX,
                             pstAttr->stSplitAttr.stNameAutoAttr.u16StartIdx);
      if (pstAttr->stSplitAttr.stNameAutoAttr.bTimeStampEnable)
        PARAM_STRING_APPEND_TO(MuxerParamStr, KEY_FILE_TIME, 1);
      if (pstAttr->stSplitAttr.stNameAutoAttr.pcPrefix)
        PARAM_STRING_APPEND(MuxerParamStr, KEY_FILE_PREFIX,
                            pstAttr->stSplitAttr.stNameAutoAttr.pcPrefix);
    } else if (pstAttr->stSplitAttr.enSplitNameType ==
               MUXER_SPLIT_NAME_TYPE_CALLBACK) {
      if (!pstAttr->stSplitAttr.stNameCallBackAttr.pcbRequestFileNames)
        return -RK_ERR_MUXER_ILLEGAL_PARAM;
      // KEY_PATH no use for this mode. but must exist.
      PARAM_STRING_APPEND(MuxerParamStr, KEY_PATH, "/tmp/");
      // Callbakc func will set by flow->Control()
    } else {
      RKMEDIA_LOGE("[%s]: AutoSplit: not support name type:%d\n", __func__,
                   pstAttr->stSplitAttr.enSplitNameType);
      return -RK_ERR_MUXER_ILLEGAL_PARAM;
    }
  } else {
    RKMEDIA_LOGE("[%s]: not support mode:%d\n", __func__, pstAttr->enMode);
    return -RK_ERR_MUXER_ILLEGAL_PARAM;
  }

  RKMEDIA_LOGD("[%s]: muxer id: %d(s)\n", __func__, pstAttr->u32MuxerId);
  PARAM_STRING_APPEND_TO(MuxerParamStr, KEY_MUXER_ID, pstAttr->u32MuxerId);

  RKMEDIA_LOGD("[%s]: pre-record time: %d(s)\n", __func__,
               pstAttr->u32PreRecTimeSec);
  PARAM_STRING_APPEND_TO(MuxerParamStr, KEY_PRE_RECORD_TIME,
                         pstAttr->u32PreRecTimeSec);

  RKMEDIA_LOGD("[%s]: pre-record cache time: %d(s)\n", __func__,
               pstAttr->u32PreRecCacheTime);
  PARAM_STRING_APPEND_TO(MuxerParamStr, KEY_PRE_RECORD_CACHE_TIME,
                         pstAttr->u32PreRecCacheTime);

  switch (pstAttr->enType) {
  case MUXER_TYPE_MP4:
    PARAM_STRING_APPEND(MuxerParamStr, KEY_OUTPUTDATATYPE, "mp4");
    break;
  case MUXER_TYPE_MPEGTS:
    PARAM_STRING_APPEND(MuxerParamStr, KEY_OUTPUTDATATYPE, "mpegts");
    break;
  default:
    RKMEDIA_LOGE("[%s]: not support type:%d\n", __func__, pstAttr->enType);
    return -RK_ERR_MUXER_ILLEGAL_PARAM;
  }

  // VideoParam check: ToDo....
  // AudioParam check: ToDo....

  std::string VideoParamStr = "";
  PARAM_STRING_APPEND(
      VideoParamStr, KEY_INPUTDATATYPE,
      ImageTypeToString(pstAttr->stVideoStreamParam.enImageType));
  PARAM_STRING_APPEND_TO(VideoParamStr, KEY_BUFFER_WIDTH,
                         pstAttr->stVideoStreamParam.u32Width);
  PARAM_STRING_APPEND_TO(VideoParamStr, KEY_BUFFER_HEIGHT,
                         pstAttr->stVideoStreamParam.u32Height);
  PARAM_STRING_APPEND_TO(VideoParamStr, KEY_BUFFER_VIR_WIDTH,
                         pstAttr->stVideoStreamParam.u32Width);
  PARAM_STRING_APPEND_TO(VideoParamStr, KEY_BUFFER_VIR_HEIGHT,
                         pstAttr->stVideoStreamParam.u32Height);

  std::stringstream FpsStrStream;
  std::string FpsStr;
  FpsStrStream << pstAttr->stVideoStreamParam.u16Fps;
  FpsStrStream << "/";
  FpsStrStream << 1;
  FpsStrStream >> FpsStr;
  PARAM_STRING_APPEND(VideoParamStr, KEY_FPS, FpsStr);
  PARAM_STRING_APPEND(VideoParamStr, KEY_FPS_IN,
                      "1/1"); // no use for muxer, but must exist.
  PARAM_STRING_APPEND_TO(VideoParamStr, KEY_COMPRESS_BITRATE,
                         pstAttr->stVideoStreamParam.u32BitRate);
  PARAM_STRING_APPEND_TO(VideoParamStr, KEY_LEVEL,
                         pstAttr->stVideoStreamParam.u16Level);
  PARAM_STRING_APPEND_TO(VideoParamStr, KEY_PROFILE,
                         pstAttr->stVideoStreamParam.u16Profile);
  PARAM_STRING_APPEND(VideoParamStr, KEY_OUTPUTDATATYPE,
                      CodecToString(pstAttr->stVideoStreamParam.enCodecType));

  std::string AudioParamStr = "";
  if (pstAttr->stAudioStreamParam.u32Channels &&
      pstAttr->stAudioStreamParam.u32SampleRate) {
    PARAM_STRING_APPEND(
        AudioParamStr, KEY_INPUTDATATYPE,
        SampleFormatToString(pstAttr->stAudioStreamParam.enSampFmt));
    PARAM_STRING_APPEND_TO(AudioParamStr, KEY_CHANNELS,
                           pstAttr->stAudioStreamParam.u32Channels);
    PARAM_STRING_APPEND_TO(AudioParamStr, KEY_SAMPLE_RATE,
                           pstAttr->stAudioStreamParam.u32SampleRate);
    PARAM_STRING_APPEND_TO(AudioParamStr, KEY_FRAMES,
                           pstAttr->stAudioStreamParam.u32NbSamples);
    PARAM_STRING_APPEND_TO(AudioParamStr, KEY_COMPRESS_BITRATE,
                           0); // no use, but must exist.
    PARAM_STRING_APPEND(AudioParamStr, KEY_FLOAT_QUALITY,
                        "1.0"); // no use, but must exist.
    PARAM_STRING_APPEND(AudioParamStr, KEY_OUTPUTDATATYPE,
                        CodecToString(pstAttr->stAudioStreamParam.enCodecType));
  }

  g_muxer_mtx.lock();
  if (g_muxer_chns[VmChn].status != CHN_STATUS_CLOSED) {
    g_muxer_mtx.unlock();
    return -RK_ERR_MUXER_EXIST;
  }

  std::string FlowParamStr =
      easymedia::JoinFlowParam(MuxerParamStr, 2, VideoParamStr, AudioParamStr);
  RKMEDIA_LOGD("MUXER Flow: %s\n", FlowParamStr.c_str());
  auto MuxerFlow = easymedia::REFLECTOR(Flow)::Create<easymedia::Flow>(
      "muxer_flow", FlowParamStr.c_str());
  if (!MuxerFlow) {
    RKMEDIA_LOGE("[%s]: Create flow failed! params:%s\n", __func__,
                 FlowParamStr.c_str());
    g_muxer_chns[VmChn].status = CHN_STATUS_CLOSED;
    g_muxer_mtx.unlock();
    return -RK_ERR_MUXER_ILLEGAL_PARAM;
  }

  if (pstAttr->enMode == MUXER_MODE_AUTOSPLIT &&
      pstAttr->stSplitAttr.enSplitNameType == MUXER_SPLIT_NAME_TYPE_CALLBACK) {
    RKMEDIA_LOGD(
        "[%s]: auto split with [name callback] type. cb:%p, handle:%p\n",
        __func__, pstAttr->stSplitAttr.stNameCallBackAttr.pcbRequestFileNames,
        pstAttr->stSplitAttr.stNameCallBackAttr.pCallBackHandle);
    if (MuxerFlow->Control(
            easymedia::S_MUXER_FILE_NAME_CB,
            pstAttr->stSplitAttr.stNameCallBackAttr.pcbRequestFileNames,
            pstAttr->stSplitAttr.stNameCallBackAttr.pCallBackHandle)) {
      RKMEDIA_LOGE("[%s]: set name callback failed!\n", __func__);
      MuxerFlow.reset();
      g_muxer_chns[VmChn].status = CHN_STATUS_CLOSED;
      g_muxer_mtx.unlock();
      return -RK_ERR_MUXER_ILLEGAL_PARAM;
    }
  }

  g_muxer_chns[VmChn].rkmedia_flow = MuxerFlow;
  RkmediaChnInitBuffer(&g_muxer_chns[VmChn]);
  g_muxer_chns[VmChn].status = CHN_STATUS_OPEN;
  g_muxer_mtx.unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_MUXER_DisableChn(MUXER_CHN VmChn) {
  if ((VmChn < 0) || (VmChn >= MUXER_MAX_CHN_NUM))
    return -RK_ERR_MUXER_INVALID_CHNID;

  if (InEvent(RK_ID_MUXER, VmChn))
    return -RK_ERR_MUXER_BUSY;
  std::shared_ptr<Flow> retired;
  std::lock_guard<std::mutex> guard(g_muxer_mtx);
  auto &channel = g_muxer_chns[VmChn];
  if (channel.status == CHN_STATUS_BIND)
    return -RK_ERR_MUXER_BUSY;
  retired.swap(channel.rkmedia_flow);
  RkmediaChnClearBuffer(&channel);
  channel.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_MUXER_Bind(const MPP_CHN_S *pstSrcChn,
                         const MUXER_CHN_S *pstDestChn) {
  std::shared_ptr<easymedia::Flow> src;
  std::shared_ptr<easymedia::Flow> sink;
  RkmediaChannel *src_chn = NULL;
  RkmediaChannel *dst_chn = NULL;
  std::mutex *src_mutex = NULL;
  std::mutex *dst_mutex = NULL;
  RK_S32 src_out_idx = 0;
  RK_S32 dst_in_idx = 0;

  if (!ValidChannel(pstSrcChn) || !pstDestChn || pstDestChn->s32ChnId < 0 ||
      pstDestChn->s32ChnId >= MUXER_MAX_CHN_NUM)
    return -RK_ERR_MUXER_ILLEGAL_PARAM;

  RKMEDIA_LOGI("%s: Bind Mode[%s]:Chn[%d] to Mode[%s]:Chn[%d]...\n", __func__,
               ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId,
               ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);

  switch (pstSrcChn->enModId) {
  case RK_ID_VENC:
    src = g_venc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_venc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_venc_mtx;
    break;
  case RK_ID_AENC:
    src = g_aenc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_aenc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_aenc_mtx;
    break;
  default:
    return -RK_ERR_MUXER_NOTSUPPORT;
  }

  if (!src_chn || (src_chn->status < CHN_STATUS_OPEN) || !src) {
    RKMEDIA_LOGE("%s Src Mode[%s]:Chn[%d] is not ready!\n", __func__,
                 ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId);
    return -RK_ERR_MUXER_NOTREADY;
  }

  sink = g_muxer_chns[pstDestChn->s32ChnId].rkmedia_flow;
  dst_chn = &g_muxer_chns[pstDestChn->s32ChnId];
  dst_mutex = &g_muxer_mtx;

  if ((!dst_chn || (dst_chn->status < CHN_STATUS_OPEN) || !sink)) {
    RKMEDIA_LOGE("%s Dst Mode[%s]:Chn[%d] is not ready!\n", __func__,
                 ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);
    return -RK_ERR_MUXER_NOTREADY;
  }

  switch (pstDestChn->enChnType) {
  case MUXER_CHN_TYPE_VIDEO:
    dst_in_idx = 0;
    break;
  case MUXER_CHN_TYPE_AUDIO:
    dst_in_idx = 1;
    break;
  default:
    RKMEDIA_LOGE("[%s]: not support chn type:%d\n", __func__,
                 pstDestChn->enChnType);
    return -RK_ERR_MUXER_ILLEGAL_PARAM;
  }

  src_mutex->lock();
  // Rkmedia flow bind
  if (!src->AddDownFlow(sink, src_out_idx, dst_in_idx)) {
    src_mutex->unlock();
    RKMEDIA_LOGE(
        "%s Mode[%s]:Chn[%d]:Out[%d] -> Mode[%s]:Chn[%d]:In[%d] failed!\n",
        __func__, ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId,
        src_out_idx, ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId,
        dst_in_idx);
    return -RK_ERR_MUXER_NOTREADY;
  }

  if ((src_chn->rkmedia_out_cb_status == CHN_OUT_CB_INIT) ||
      (src_chn->rkmedia_out_cb_status == CHN_OUT_CB_CLOSE)) {
    RKMEDIA_LOGD("%s: disable rkmedia flow output callback!\n", __func__);
    src_chn->rkmedia_out_cb_status = CHN_OUT_CB_CLOSE;
    src->SetOutputCallBack(NULL, NULL);
    RkmediaChnClearBuffer(src_chn);
  }

  // change status frome OPEN to BIND.
  src_chn->status = CHN_STATUS_BIND;
  src_chn->bind_ref_nxt++;
  src_mutex->unlock();

  dst_mutex->lock();
  dst_chn->status = CHN_STATUS_BIND;
  dst_chn->bind_ref_pre++;
  dst_mutex->unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_MUXER_UnBind(const MPP_CHN_S *pstSrcChn,
                           const MUXER_CHN_S *pstDestChn) {
  std::shared_ptr<easymedia::Flow> src;
  std::shared_ptr<easymedia::Flow> sink;
  RkmediaChannel *src_chn = NULL;
  RkmediaChannel *dst_chn = NULL;
  std::mutex *src_mutex = NULL;
  std::mutex *dst_mutex = NULL;

  if (!ValidChannel(pstSrcChn) || !pstDestChn || pstDestChn->s32ChnId < 0 ||
      pstDestChn->s32ChnId >= MUXER_MAX_CHN_NUM)
    return -RK_ERR_MUXER_ILLEGAL_PARAM;

  RKMEDIA_LOGI("%s: Bind Mode[%s]:Chn[%d] to Mode[%s]:Chn[%d]...\n", __func__,
               ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId,
               ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);

  switch (pstSrcChn->enModId) {
  case RK_ID_VENC:
    src = g_venc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_venc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_venc_mtx;
    break;
  case RK_ID_AENC:
    src = g_aenc_chns[pstSrcChn->s32ChnId].rkmedia_flow;
    src_chn = &g_aenc_chns[pstSrcChn->s32ChnId];
    src_mutex = &g_aenc_mtx;
    break;
  default:
    return -RK_ERR_MUXER_NOTSUPPORT;
  }

  if (!src_chn || (src_chn->status < CHN_STATUS_OPEN) || !src) {
    RKMEDIA_LOGE("%s Src Mode[%s]:Chn[%d] is not ready!\n", __func__,
                 ModIdToString(pstSrcChn->enModId), pstSrcChn->s32ChnId);
    return -RK_ERR_MUXER_NOTREADY;
  }

  sink = g_muxer_chns[pstDestChn->s32ChnId].rkmedia_flow;
  dst_chn = &g_muxer_chns[pstDestChn->s32ChnId];
  dst_mutex = &g_muxer_mtx;

  if ((!dst_chn || (dst_chn->status < CHN_STATUS_OPEN) || !sink)) {
    RKMEDIA_LOGE("%s Dst Mode[%s]:Chn[%d] is not ready!\n", __func__,
                 ModIdToString(pstDestChn->enModId), pstDestChn->s32ChnId);
    return -RK_ERR_MUXER_NOTREADY;
  }

  src_mutex->lock();
  // Rkmedia flow unbind
  src->RemoveDownFlow(sink);
  src_chn->bind_ref_nxt--;
  // change status frome BIND to OPEN.
  if ((src_chn->bind_ref_nxt <= 0) && (src_chn->bind_ref_pre <= 0)) {
    src_chn->status = CHN_STATUS_OPEN;
    src_chn->bind_ref_pre = 0;
    src_chn->bind_ref_nxt = 0;
  }
  src_mutex->unlock();

  dst_mutex->lock();
  dst_chn->bind_ref_pre--;
  // change status frome BIND to OPEN.
  if ((dst_chn->bind_ref_nxt <= 0) && (dst_chn->bind_ref_pre <= 0)) {
    dst_chn->status = CHN_STATUS_OPEN;
    dst_chn->bind_ref_pre = 0;
    dst_chn->bind_ref_nxt = 0;
  }
  dst_mutex->unlock();

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_MUXER_StreamStart(MUXER_CHN VmChn) {
  if ((VmChn < 0) || (VmChn >= MUXER_MAX_CHN_NUM))
    return -RK_ERR_MUXER_INVALID_CHNID;

  std::shared_ptr<Flow> flow;
  {
    std::lock_guard<std::mutex> guard(g_muxer_mtx);
    if (g_muxer_chns[VmChn].status < CHN_STATUS_OPEN)
      return -RK_ERR_MUXER_NOTREADY;
    flow = g_muxer_chns[VmChn].rkmedia_flow;
  }
  if (!flow)
    return -RK_ERR_MUXER_BUSY;
  // StartStream can invoke the application callback synchronously.
  int ret = flow->Control(easymedia::S_START_SRTEAM, 1);
  return (ret == 0) ? RK_ERR_SYS_OK : RK_ERR_MUXER_ILLEGAL_PARAM;
}

RK_S32 RK_MPI_MUXER_StreamStop(MUXER_CHN VmChn) {
  if ((VmChn < 0) || (VmChn >= MUXER_MAX_CHN_NUM))
    return -RK_ERR_MUXER_INVALID_CHNID;

  g_muxer_mtx.lock();
  if (g_muxer_chns[VmChn].status < CHN_STATUS_OPEN) {
    g_muxer_mtx.unlock();
    return -RK_ERR_MUXER_NOTREADY;
  }

  if (!g_muxer_chns[VmChn].rkmedia_flow) {
    g_muxer_mtx.unlock();
    return -RK_ERR_MUXER_BUSY;
  }

  int ret =
      g_muxer_chns[VmChn].rkmedia_flow->Control(easymedia::S_STOP_SRTEAM, 0);
  g_muxer_mtx.unlock();

  return (ret == 0) ? RK_ERR_SYS_OK : RK_ERR_MUXER_ILLEGAL_PARAM;
}

RK_S32 RK_MPI_MUXER_ManualSplit(MUXER_CHN VmChn,
                                MUXER_MANUAL_SPLIT_ATTR_S *pstSplitAttr) {
  if ((VmChn < 0) || (VmChn >= MUXER_MAX_CHN_NUM))
    return -RK_ERR_MUXER_INVALID_CHNID;

  if (!pstSplitAttr)
    return -RK_ERR_MUXER_ILLEGAL_PARAM;
  if (pstSplitAttr->enManualType != MUXER_PRE_MANUAL_SPLIT) {
    RKMEDIA_LOGE("[%s]: Unsupported manual split type: %d\n", __func__,
                 pstSplitAttr->enManualType);
    return -RK_ERR_MUXER_ILLEGAL_PARAM;
  }

  g_muxer_mtx.lock();
  if (g_muxer_chns[VmChn].status < CHN_STATUS_OPEN) {
    g_muxer_mtx.unlock();
    return -RK_ERR_MUXER_NOTREADY;
  }

  if (!g_muxer_chns[VmChn].rkmedia_flow) {
    g_muxer_mtx.unlock();
    return -RK_ERR_MUXER_BUSY;
  }

  int ret = g_muxer_chns[VmChn].rkmedia_flow->Control(
      easymedia::S_MANUAL_SPLIT_STREAM,
      pstSplitAttr->stPreSplitAttr.u32DurationSec);
  g_muxer_mtx.unlock();

  return (ret == 0) ? RK_ERR_SYS_OK : RK_ERR_MUXER_ILLEGAL_PARAM;
}

RK_S32 RK_MPI_VMIX_ShowChn(VMIX_DEV VmDev, VMIX_CHN VmChn) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if ((VmChn < 0) || (VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  if (dev.VmChns[VmChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VMIX_NOTOPEN;
  if (dev.rkmedia_flow->Control(S_RGA_SHOW, &VmChn))
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VMIX_HideChn(VMIX_DEV VmDev, VMIX_CHN VmChn) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if ((VmChn < 0) || (VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  if (dev.VmChns[VmChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VMIX_NOTOPEN;
  if (dev.rkmedia_flow->Control(S_RGA_HIDE, &VmChn))
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VMIX_RGN_SetBitMap(VMIX_DEV VmDev, VMIX_CHN VmChn,
                                 const OSD_REGION_INFO_S *pstRgnInfo,
                                 const BITMAP_S *pstBitmap) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if ((VmChn < 0) || (VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  if (!pstRgnInfo)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  if (dev.VmChns[VmChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VMIX_NOTOPEN;
  auto &r = *pstRgnInfo;
  if (static_cast<unsigned>(r.enRegionId) >= OSD_REGIONS_CNT)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  ImageOsd osd = {};
  osd.priv = VmChn;
  osd.id = r.enRegionId;
  osd.enable = r.u8Enable;
  if (osd.enable) {
    if (!pstBitmap || !pstBitmap->pData || !r.u32Width || !r.u32Height ||
        r.u32Width != pstBitmap->u32Width || r.u32Height != pstBitmap->u32Height ||
        uint64_t(r.u32PosX) + r.u32Width > dev.width ||
        uint64_t(r.u32PosY) + r.u32Height > dev.height ||
        pstBitmap->enPixelFormat != PIXEL_FORMAT_ARGB_8888)
      return -RK_ERR_VMIX_ILLEGAL_PARAM;
    osd.x = r.u32PosX;
    osd.y = r.u32PosY;
    osd.w = r.u32Width;
    osd.h = r.u32Height;
    osd.data = pstBitmap->pData;
    osd.pix_fmt = PIX_FMT_ARGB8888;
  }
  if (dev.rkmedia_flow->Control(S_RGA_OSD_INFO, &osd))
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  return RK_ERR_SYS_OK;
}

RK_S32 _RK_MPI_VMIX_GetChnRegionLuma(VMIX_DEV VmDev, VMIX_CHN VmChn,
                                     const VIDEO_REGION_INFO_S *pstRegionInfo,
                                     RK_U64 *pu64LumaData, RK_S32 s32MilliSec,
                                     RK_S32 offset) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if (offset && (VmChn < 0 || VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  if (!pstRegionInfo || !pu64LumaData || !pstRegionInfo->pstRegion ||
      !pstRegionInfo->u32RegionNum || pstRegionInfo->u32RegionNum > REGION_LUMA_MAX)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;

  auto &dev = g_vmix_dev[VmDev];
  std::unique_lock<std::mutex> guard(dev.VmMtx);
  if (!offset) {
    // Device luma is measured after the last enabled mixer input.
    VmChn = int(dev.u16ChnCnt) - 1;
    while (VmChn >= 0 && dev.VmChns[VmChn].status < CHN_STATUS_OPEN)
      --VmChn;
  }
  if (VmChn < 0 || dev.VmChns[VmChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VMIX_NOTOPEN;
  auto flow = dev.rkmedia_flow;
  auto &area = dev.stDstRect[VmChn];
  for (RK_U32 i = 0; i < pstRegionInfo->u32RegionNum; ++i) {
    if (!MixerRectValid(pstRegionInfo->pstRegion[i],
                        offset ? area.u32Width : dev.width,
                        offset ? area.u32Height : dev.height))
      return -RK_ERR_VMIX_ILLEGAL_PARAM;
  }

  ImageRegionLuma region_luma;
  memset(&region_luma, 0, sizeof(ImageRegionLuma));
  region_luma.priv = VmChn;
  region_luma.region_num = pstRegionInfo->u32RegionNum;
  region_luma.ms = s32MilliSec;
  region_luma.offset = offset;
  for (RK_U32 i = 0; i < region_luma.region_num; i++) {
    region_luma.region[i].x = pstRegionInfo->pstRegion[i].s32X;
    region_luma.region[i].y = pstRegionInfo->pstRegion[i].s32Y;
    region_luma.region[i].w = pstRegionInfo->pstRegion[i].u32Width;
    region_luma.region[i].h = pstRegionInfo->pstRegion[i].u32Height;
  }
  MixerLuma query{region_luma, guard};
  if (flow->Control(kMixerReadLuma, &query))
    return -RK_ERR_VMIX_ILLEGAL_PARAM;

  memcpy(pu64LumaData, region_luma.luma_data,
         sizeof(RK_U64) * region_luma.region_num);
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VMIX_GetChnRegionLuma(VMIX_DEV VmDev, VMIX_CHN VmChn,
                                    const VIDEO_REGION_INFO_S *pstRegionInfo,
                                    RK_U64 *pu64LumaData, RK_S32 s32MilliSec) {
  return _RK_MPI_VMIX_GetChnRegionLuma(VmDev, VmChn, pstRegionInfo,
                                       pu64LumaData, s32MilliSec, 1);
}

RK_S32 RK_MPI_VMIX_GetRegionLuma(VMIX_DEV VmDev,
                                 const VIDEO_REGION_INFO_S *pstRegionInfo,
                                 RK_U64 *pu64LumaData, RK_S32 s32MilliSec) {
  return _RK_MPI_VMIX_GetChnRegionLuma(VmDev, 0,
                                       pstRegionInfo, pu64LumaData, s32MilliSec,
                                       0);
}

RK_S32 RK_MPI_VMIX_RGN_SetCover(VMIX_DEV VmDev, VMIX_CHN VmChn,
                                const OSD_REGION_INFO_S *pstRgnInfo,
                                const COVER_INFO_S *pstCoverInfo) {
  if ((VmDev < 0) || (VmDev >= VMIX_MAX_DEV_NUM))
    return -RK_ERR_VMIX_INVALID_DEVID;

  if ((VmChn < 0) || (VmChn >= VMIX_MAX_CHN_NUM))
    return -RK_ERR_VMIX_INVALID_CHNID;

  if (!pstRgnInfo)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;

  auto &dev = g_vmix_dev[VmDev];
  std::lock_guard<std::mutex> guard(dev.VmMtx);
  if (dev.VmChns[VmChn].status < CHN_STATUS_OPEN)
    return -RK_ERR_VMIX_NOTOPEN;
  const auto &r = *pstRgnInfo;
  if (static_cast<unsigned>(r.enRegionId) >= OSD_REGIONS_CNT)
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  ImageBorder line = {};
  line.id = VMIX_MAX_LINE_NUM + r.enRegionId;
  line.enable = r.u8Enable;
  line.priv = VmChn;
  line.offset = 1;
  if (line.enable) {
    const auto &area = dev.stDstRect[VmChn];
    if (!pstCoverInfo || pstCoverInfo->enPixelFormat != PIXEL_FORMAT_ARGB_8888 ||
        !r.u32Width || !r.u32Height ||
        uint64_t(r.u32PosX) + r.u32Width > area.u32Width ||
        uint64_t(r.u32PosY) + r.u32Height > area.u32Height)
      return -RK_ERR_VMIX_ILLEGAL_PARAM;
    line.x = r.u32PosX;
    line.y = r.u32PosY;
    line.w = r.u32Width;
    line.h = r.u32Height;
    line.color = pstCoverInfo->u32Color;
  }
  if (dev.rkmedia_flow->Control(S_RGA_LINE_INFO, &line))
    return -RK_ERR_VMIX_ILLEGAL_PARAM;
  return RK_ERR_SYS_OK;
}

/********************************************************************
 * Vp api
 ********************************************************************/
RK_S32 RK_MPI_VP_SetChnAttr(VP_PIPE VpPipe, VP_CHN VpChn,
                            const VP_CHN_ATTR_S *pstChnAttr) {
  if ((VpPipe < 0) || (VpChn < 0) || (VpChn >= VP_MAX_CHN_NUM))
    return -RK_ERR_VP_INVALID_CHNID;

  if (!pstChnAttr || !pstChnAttr->pcVideoNode || !*pstChnAttr->pcVideoNode ||
      !pstChnAttr->u32Width || !pstChnAttr->u32Height ||
      pstChnAttr->u32Width > INT_MAX || pstChnAttr->u32Height > INT_MAX ||
      pstChnAttr->u32BufCnt < 2 || pstChnAttr->u32BufCnt > INT_MAX ||
      ImageTypeToString(pstChnAttr->enPixFmt).empty())
    return -RK_ERR_VP_ILLEGAL_PARAM;

  std::lock_guard<std::mutex> guard(g_vp_mtx);
  auto &ch = g_vp_chns[VpChn];
  if (ch.status != CHN_STATUS_CLOSED)
    return -RK_ERR_VP_BUSY;
  ch.device_node = pstChnAttr->pcVideoNode;
  ch.vp_attr.attr = *pstChnAttr;
  ch.vp_attr.attr.pcVideoNode = ch.device_node.c_str();
  ch.status = CHN_STATUS_READY;

  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VP_EnableChn(VP_PIPE VpPipe, VP_CHN VpChn) {
  if ((VpPipe < 0) || (VpChn < 0) || (VpChn >= VP_MAX_CHN_NUM))
    return -RK_ERR_VP_INVALID_CHNID;

  g_vp_mtx.lock();
  if (g_vp_chns[VpChn].status != CHN_STATUS_READY) {
    g_vp_mtx.unlock();
    return (g_vp_chns[VpChn].status > CHN_STATUS_READY) ? -RK_ERR_VP_EXIST
                                                        : -RK_ERR_VP_NOT_CONFIG;
  }

  RKMEDIA_LOGI("%s: Enable VP[%d:%d]:%s, %dx%d Start...\n", __func__, VpPipe,
               VpChn, g_vp_chns[VpChn].vp_attr.attr.pcVideoNode,
               g_vp_chns[VpChn].vp_attr.attr.u32Width,
               g_vp_chns[VpChn].vp_attr.attr.u32Height);

  // Writing yuv to camera
  std::string flow_name = "output_stream";
  std::string flow_param;
  PARAM_STRING_APPEND(flow_param, KEY_NAME, "v4l2_output_stream");
  std::string stream_param;
  PARAM_STRING_APPEND_TO(stream_param, KEY_CAMERA_ID, VpPipe);
  PARAM_STRING_APPEND(stream_param, KEY_DEVICE,
                      g_vp_chns[VpChn].vp_attr.attr.pcVideoNode);
  PARAM_STRING_APPEND(stream_param, KEY_V4L2_CAP_TYPE,
                      KEY_V4L2_C_TYPE(VIDEO_OUTPUT));
  RK_U8 u8DbgFlag = 0;
  if (u8DbgFlag) {
    PARAM_STRING_APPEND_TO(stream_param, KEY_USE_LIBV4L2, 0);
    PARAM_STRING_APPEND(stream_param, KEY_V4L2_MEM_TYPE,
                        KEY_V4L2_M_TYPE(MEMORY_DMABUF));
  } else {
#ifdef HAVE_LIBV4L2
    PARAM_STRING_APPEND_TO(stream_param, KEY_USE_LIBV4L2, 1);
#endif
    if (g_vp_chns[VpChn].vp_attr.attr.enBufType == VP_CHN_BUF_TYPE_MMAP) {
      PARAM_STRING_APPEND(stream_param, KEY_V4L2_MEM_TYPE,
                          KEY_V4L2_M_TYPE(MEMORY_MMAP));
    } else {
      PARAM_STRING_APPEND(stream_param, KEY_V4L2_MEM_TYPE,
                          KEY_V4L2_M_TYPE(MEMORY_DMABUF));
    }
  }

  PARAM_STRING_APPEND_TO(stream_param, KEY_FRAMES,
                         g_vp_chns[VpChn].vp_attr.attr.u32BufCnt);
  PARAM_STRING_APPEND(
      stream_param, KEY_INPUTDATATYPE,
      ImageTypeToString(g_vp_chns[VpChn].vp_attr.attr.enPixFmt));
  PARAM_STRING_APPEND_TO(stream_param, KEY_BUFFER_WIDTH,
                         g_vp_chns[VpChn].vp_attr.attr.u32Width);
  PARAM_STRING_APPEND_TO(stream_param, KEY_BUFFER_HEIGHT,
                         g_vp_chns[VpChn].vp_attr.attr.u32Height);
  flow_param = easymedia::JoinFlowParam(flow_param, 1, stream_param);
  RKMEDIA_LOGD("#VP: v4l2 output flow param:\n%s\n", flow_param.c_str());
  RK_S8 s8RetryCnt = 3;
  while (s8RetryCnt > 0) {
    g_vp_chns[VpChn].rkmedia_flow = easymedia::REFLECTOR(
        Flow)::Create<easymedia::Flow>(flow_name.c_str(), flow_param.c_str());
    if (g_vp_chns[VpChn].rkmedia_flow)
      break; // Stop while
    RKMEDIA_LOGW(
        "VP[%d]:\"%s\" buffer may be occupied by other modules or apps, "
        "try again...\n",
        VpChn, g_vp_chns[VpChn].vp_attr.attr.pcVideoNode);
    s8RetryCnt--;
    msleep(50);
  }

  if (!g_vp_chns[VpChn].rkmedia_flow) {
    g_vp_mtx.unlock();
    return -RK_ERR_VP_BUSY;
  }

  g_vp_chns[VpChn].status = CHN_STATUS_OPEN;

  RKMEDIA_LOGI("%s: Enable VP[%d:%d]:%s, %dx%d End...\n", __func__, VpPipe,
               VpChn, g_vp_chns[VpChn].vp_attr.attr.pcVideoNode,
               g_vp_chns[VpChn].vp_attr.attr.u32Width,
               g_vp_chns[VpChn].vp_attr.attr.u32Height);

  g_vp_mtx.unlock();
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_VP_DisableChn(VP_PIPE VpPipe, VP_CHN VpChn) {
  if ((VpPipe < 0) || (VpChn < 0) || (VpChn >= VP_MAX_CHN_NUM))
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  auto &channel = g_vp_chns[VpChn];
  if (OutputCallbackScope::Contains(&channel))
    return -RK_ERR_VP_BUSY;
  std::unique_lock<std::mutex> guard(g_vp_mtx);
  if (channel.status == CHN_STATUS_CLOSED)
    return RK_ERR_SYS_OK;
  if (channel.status == CHN_STATUS_BIND || channel.status == CHN_STATUS_STOPPING)
    return -RK_ERR_SYS_NOT_PERM;
  channel.status = CHN_STATUS_STOPPING;
  auto flow = std::move(channel.rkmedia_flow);
  guard.unlock();
  if (flow)
    flow->SetOutputCallBack(nullptr, nullptr);
  RkmediaChnClearBuffer(&channel);
  flow.reset();
  guard.lock();
  channel.out_cb = nullptr;
  channel.status = CHN_STATUS_CLOSED;
  return RK_ERR_SYS_OK;
}
