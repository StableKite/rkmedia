// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "mpp_encoder.h"
#include "../motion_metadata.h"

#include <assert.h>
#include <errno.h>
#include <climits>
#include <time.h>
#include <unistd.h>
#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
#include <sys/mman.h>
#endif

#include <memory>
#include <new>
#ifdef RKMEDIA_MPP_HAS_ROI2
#include "vepu580_roi.h"
#endif
#include <fstream>

#ifdef RGA_OSD_ENABLE
#include "rga_c_api.h"
#include "../rkrga/regions.h"
#include "rga_filter.h"
#endif // RGA_OSD_ENABLE

#include "buffer.h"
#include "utils.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_VENC

namespace easymedia {

static void GetRoiDimensions(const VideoConfig &cfg, int &width, int &height) {
  const auto &image = cfg.image_cfg;
  width = image.rect_info.w ? image.rect_info.w : image.image_info.width;
  height = image.rect_info.h ? image.rect_info.h : image.image_info.height;
  if (cfg.rotation == 90 || cfg.rotation == 270)
    std::swap(width, height);
}

enum class EncoderSoc { Generic, Rk3588, Rv1126b };

static EncoderSoc GetEncoderSoc() {
  static const auto match = [] {
    std::ifstream file("/proc/device-tree/compatible", std::ios::binary);
    std::string soc;
    while (std::getline(file, soc, '\0')) {
      if (soc == "rockchip,rk3588" || soc == "rockchip,rk3588s")
        return EncoderSoc::Rk3588;
      if (soc == "rockchip,rv1126b")
        return EncoderSoc::Rv1126b;
    }
    return EncoderSoc::Generic;
  }();
  return match;
}

static bool IsRk3588() { return GetEncoderSoc() == EncoderSoc::Rk3588; }

#ifdef RKMEDIA_MPP_HAS_ROI2
// KEY_ROI_DATA2 describes hardware-specific maps. Other encoders and older
// MPP releases continue to receive the original list of pixel rectangles.
class EncoderRoiMap {
public:
  EncoderRoiMap(int w, int h, bool hevc) : width(w), height(h), h265(hevc) {}
  EncoderRoiMap(const EncoderRoiMap &) = delete;
  EncoderRoiMap &operator=(const EncoderRoiMap &) = delete;
  ~EncoderRoiMap() {
    if (config.base_cfg_buf)
      mpp_buffer_put(config.base_cfg_buf);
    if (config.qp_cfg_buf)
      mpp_buffer_put(config.qp_cfg_buf);
  }

  int Init(const MppEncROICfg &regions) {
    vepu580::RoiLayout layout(width, height, h265);
    auto &base = config.base_cfg_buf;
    auto &qp = config.qp_cfg_buf;
    if (mpp_buffer_get(nullptr, &base, layout.BaseSize()) || !base ||
        mpp_buffer_get(nullptr, &qp, layout.QpSize()) || !qp)
      return -ENOMEM;
    if (mpp_buffer_get_size(base) < layout.BaseSize() ||
        mpp_buffer_get_size(qp) < layout.QpSize())
      return -EIO;
    auto b = static_cast<uint8_t *>(mpp_buffer_get_ptr(base));
    auto q = static_cast<uint8_t *>(mpp_buffer_get_ptr(qp));
    if (!b || !q)
      return -EIO;
    MediaBuffer flags(b, layout.BaseSize(), mpp_buffer_get_fd(base));
    MediaBuffer values(q, layout.QpSize(), mpp_buffer_get_fd(qp));
    flags.BeginCPUAccess(false);
    values.BeginCPUAccess(false);
    layout.Write(regions, b, q);
    values.EndCPUAccess(false);
    flags.EndCPUAccess(false);
    config.roi_qp_en = 1;
    return 0;
  }

  const int width, height;
  const bool h265;
  MppEncROICfg2 config = {};
};
#endif

MPPEncoder::MPPEncoder()
    : coding_type(MPP_VIDEO_CodingAutoDetect), output_mb_flags(0),
      encoder_sta_en(false), encoded_bps(0), encoded_fps(0),
      stream_size_1s(0), frame_cnt_1s(0), last_ts(0),
      cur_ts(0), userdata_len(0), userdata_frame_id(0),
      userdata_all_frame_en(0) {
#ifdef MPP_SUPPORT_HW_OSD
  // reset osd data.
  memset(&osd_data, 0, sizeof(osd_data));
  memset(&osd_data2, 0, sizeof(osd_data2));
  osd_buf_grp = NULL;
#endif

#ifdef RGA_OSD_ENABLE
  // reset jpeg osd data.
  for (int i = 0; i < OSD_REGIONS_CNT; i++) {
    rga_osd_data[i].data.reset();
    rga_osd_data[i].pos_x = 0;
    rga_osd_data[i].pos_y = 0;
    rga_osd_data[i].width = 0;
    rga_osd_data[i].height = 0;
    rga_osd_data[i].enable = 0;
    rga_osd_data[i].inverse = 0;
    rga_osd_data[i].region_type = REGION_TYPE_OVERLAY_EX;
    rga_osd_data[i].cover_color = 0;
  }
  rga_osd_cnt = 0;
#endif

  memset(&roi_cfg, 0, sizeof(roi_cfg));
  rc_api_brief_name = "default";
}

MPPEncoder::~MPPEncoder() {
#ifdef MPP_SUPPORT_HW_OSD
  if (osd_data.buf) {
    RKMEDIA_LOGD("MPP Encoder: free osd buff\n");
    mpp_buffer_put(osd_data.buf);
    osd_data.buf = NULL;
  }
  for (int i = 0; i < OSD_REGIONS_CNT; i++) {
    RKMEDIA_LOGD("MPP Encoder: free osd2 buff\n");
    if (osd_data2.region[i].buf) {
      mpp_buffer_put(osd_data2.region[i].buf);
      osd_data2.region[i].buf = NULL;
    }
  }
  if (osd_buf_grp) {
    RKMEDIA_LOGD("MPP Encoder: free osd buff group\n");
    mpp_buffer_group_put(osd_buf_grp);
    osd_buf_grp = NULL;
  }
#endif

#ifdef RGA_OSD_ENABLE
  // reset jpeg osd data.
  for (int i = 0; i < OSD_REGIONS_CNT; i++)
    rga_osd_data[i].data.reset();
  rga_osd_cnt = 0;
#endif

  if (roi_cfg.regions) {
    RKMEDIA_LOGD("MPP Encoder: free enc roi region buff\n");
    free(roi_cfg.regions);
    roi_cfg.regions = NULL;
  }
}

void MPPEncoder::SetMppCodeingType(MppCodingType type) {
  coding_type = type;
  if (type == MPP_VIDEO_CodingMJPEG)
    codec_type = CODEC_TYPE_JPEG;
  else if (type == MPP_VIDEO_CodingAVC)
    codec_type = CODEC_TYPE_H264;
  else if (type == MPP_VIDEO_CodingHEVC)
    codec_type = CODEC_TYPE_H265;
  // mpp always return a single nal
  if (type == MPP_VIDEO_CodingAVC || type == MPP_VIDEO_CodingHEVC)
    output_mb_flags |= MediaBuffer::kSingleNalUnit;
}

bool MPPEncoder::Init() {
  int ret = 0;
  if (coding_type == MPP_VIDEO_CodingUnused)
    return false;
#ifdef MPP_SUPPORT_HW_OSD
  ret = mpp_buffer_group_get_internal(&osd_buf_grp, MPP_BUFFER_TYPE_DRM);
  if (ret) {
    RKMEDIA_LOGE("MPP Encoder: failed to get mpp buffer group! ret=%d\n", ret);
    return false;
  }
  ret = mpp_buffer_group_limit_config(osd_buf_grp, 0, OSD_REGIONS_CNT + 1);
  if (ret) {
    RKMEDIA_LOGE("MPP Encoder: failed to limit buffer group! ret=%d\n", ret);
    return false;
  }
#endif
  auto context = std::make_shared<MPPContext>();
  MppApi *mpi = nullptr;
  ret = mpp_create(&context->ctx, &mpi);
  if (ret || !context->ctx || !mpi) {
    RKMEDIA_LOGI("mpp_create failed\n");
    return false;
  }
  ret = mpp_init(context->ctx, MPP_CTX_ENC, coding_type);
  if (ret != MPP_OK) {
    RKMEDIA_LOGI("mpp_init failed with type %d\n", coding_type);
    return false;
  }
  context->mpi = mpi;
  mpp_ctx = std::move(context);
  return true;
}

int MPPEncoder::PrepareMppFrame(const std::shared_ptr<MediaBuffer> &input,
                                std::shared_ptr<MediaBuffer> &mdinfo,
                                MppFrame &frame) {
  MppBuffer pic_buf = nullptr;
  if (input->GetType() != Type::Image) {
    RKMEDIA_LOGI("mpp encoder input source only support image buffer\n");
    return -EINVAL;
  }
  PixelFormat fmt = input->GetPixelFormat();
  if (fmt == PIX_FMT_NONE) {
    RKMEDIA_LOGI("mpp encoder input source invalid pixel format\n");
    return -EINVAL;
  }
  ImageBuffer *hw_buffer = static_cast<ImageBuffer *>(input.get());

  assert(input->GetValidSize() > 0);
  mpp_frame_set_pts(frame, hw_buffer->GetUSTimeStamp());
  mpp_frame_set_dts(frame, hw_buffer->GetUSTimeStamp());
  mpp_frame_set_width(frame, hw_buffer->GetWidth());
  mpp_frame_set_height(frame, hw_buffer->GetHeight());
  mpp_frame_set_offset_x(frame, this->GetConfig().img_cfg.rect_info.x);
  mpp_frame_set_offset_y(frame, this->GetConfig().img_cfg.rect_info.y);
  const auto mpp_format = ConvertToMppPixFmt(fmt);
  if (mpp_format == MPP_FMT_BUTT)
    return -EINVAL;
  rkmedia_mpp_set_format(frame, mpp_format);

  if (fmt == PIX_FMT_YUYV422 || fmt == PIX_FMT_UYVY422)
    mpp_frame_set_hor_stride(frame, hw_buffer->GetVirWidth() * 2);
  else
    mpp_frame_set_hor_stride(frame, hw_buffer->GetVirWidth());
  mpp_frame_set_ver_stride(frame, hw_buffer->GetVirHeight());

  MppMeta meta = mpp_frame_get_meta(frame);
  if (!meta)
    return -ENOMEM;
  mdinfo = GetMotionResult(*input);
  if (mdinfo) {
    RKMEDIA_LOGD("MPP Encoder: set mdinfo(%p, %zuBytes) to frame\n",
                 mdinfo->GetPtr(), mdinfo->GetValidSize());
#ifdef RKMEDIA_MPP_HAS_KEY_MV_LIST
    mpp_meta_set_ptr(meta, KEY_MV_LIST, mdinfo->GetPtr());
#else
    static std::once_flag missing_mv_list;
    std::call_once(missing_mv_list, [] {
      RKMEDIA_LOGW("MPP Encoder: this MPP SDK does not expose legacy "
                   "KEY_MV_LIST; skipping smart-RC MV-list metadata hint\n");
    });
#endif
  }

  if (roi_cfg.number && roi_cfg.regions) {
    RKMEDIA_LOGD("MPP Encoder: set roi cfg(cnt:%d,%p) to frame\n",
                 roi_cfg.number, roi_cfg.regions);
    int width, height;
    GetRoiDimensions(GetConfig().vid_cfg, width, height);
    // Geometry can change after the last ROI request.
    for (unsigned i = 0; i < roi_cfg.number; ++i) {
      const auto &region = roi_cfg.regions[i];
      if (region.x + region.w > width || region.y + region.h > height)
        return -EINVAL;
    }
#ifdef RKMEDIA_MPP_HAS_ROI2
    const bool hevc = coding_type == MPP_VIDEO_CodingHEVC;
    if ((hevc || coding_type == MPP_VIDEO_CodingAVC) && IsRk3588()) {
      if (width <= 0 || height <= 0 || width > 8192 || height > 8192)
        return -EINVAL;
      auto &map = mpp_ctx->roi_map;
      if (!map || map->width != width || map->height != height ||
          map->h265 != hevc) {
        auto next = std::make_shared<EncoderRoiMap>(width, height, hevc);
        const int ret = next->Init(roi_cfg);
        if (ret)
          return ret;
        map = std::move(next);
      }
      if (mpp_meta_set_ptr(meta, KEY_ROI_DATA2, &map->config))
        return -EIO;
    } else
#endif
    if (mpp_meta_set_ptr(meta, KEY_ROI_DATA, &roi_cfg))
      return -EIO;
  }

#ifdef MPP_SUPPORT_HW_OSD
  if (osd_data.num_region && osd_data.buf) {
    RKMEDIA_LOGD("MPP Encoder: set osd data(%d regions) to frame\n",
                 osd_data.num_region);
    if (mpp_meta_set_ptr(meta, KEY_OSD_DATA, &osd_data))
      return -EIO;
  }
  if (osd_data2.num_region) {
    RKMEDIA_LOGD("MPP Encoder: set osd data2(%d regions) to frame\n",
                 osd_data2.num_region);
    if (mpp_meta_set_ptr(meta, KEY_OSD_DATA2, &osd_data2))
      return -EIO;
  }
#endif // MPP_SUPPORT_HW_OSD

#ifdef RGA_OSD_ENABLE
  if (rga_osd_cnt > 0) {
    const int status = RgaOsdRegionProcess(hw_buffer);
    if (status)
      return status;
  }
#endif

  int ud_idx = 0;
  if (userdata_len) {
    RKMEDIA_LOGD("MPP Encoder: set userdata(%dBytes) to frame\n", userdata_len);
    bool skip_frame = false;
    if (!userdata_all_frame_en) {
      MediaConfig &cfg = GetConfig();
      // userdata_frame_id = 0 : first gop frame.
      if (userdata_frame_id)
        skip_frame = true;

      userdata_frame_id++;
      if (userdata_frame_id == cfg.vid_cfg.gop_size)
        userdata_frame_id = 0;
    }

    if (!skip_frame) {
      ud_datas[ud_idx].pdata = userdata;
      ud_datas[ud_idx].len = userdata_len;
      ud_datas[ud_idx].uuid = NULL;
      ud_idx++;
    }
  }

  if (input->GetDbgInfo() && input->GetDbgInfoSize()) {
    ud_datas[ud_idx].pdata = input->GetDbgInfo();
    ud_datas[ud_idx].len = input->GetDbgInfoSize();
    ud_datas[ud_idx].uuid = NULL;
    ud_idx++;
  }

  if (ud_idx) {
    ud_set.count = ud_idx;
    ud_set.datas = ud_datas;
    RKMEDIA_LOGD("MPP Encoder: userdata: ud_set.count:%d, ud_set.datas:%p...\n",
                 ud_set.count, ud_set.datas);
    mpp_meta_set_ptr(meta, KEY_USER_DATAS, &ud_set);
  }

  MPP_RET ret = init_mpp_buffer_with_content(pic_buf, input);
  if (ret) {
    RKMEDIA_LOGI("prepare picture buffer failed\n");
    return ret;
  }

  mpp_frame_set_buffer(frame, pic_buf);
  if (input->IsEOF())
    mpp_frame_set_eos(frame, 1);

  mpp_buffer_put(pic_buf);

  return 0;
}

int MPPEncoder::PrepareMppPacket(std::shared_ptr<MediaBuffer> &output,
                                 MppPacket &packet) {
  // encode_get_packet has an output-only argument. The encoder allocates
  // the packet, and we copy its payload only after checking the actual size.
  // A preallocated destination can be much smaller than a device packet.
  packet = nullptr;
  if (!output || !output->GetPtr() || output->GetValidSize() > output->GetSize())
    return -EINVAL;
  return 0;
}

// Same layout as the MPP encoder sample. The SDK may round allocation
// sizes up, but a client should see only the bytes for this frame.
static size_t MotionBytes(const VideoConfig &video, MppCodingType type) {
  const auto &image = video.image_cfg.image_info;
  if (image.vir_width <= 0 || image.vir_height <= 0 ||
      (type != MPP_VIDEO_CodingAVC && type != MPP_VIDEO_CodingHEVC))
    return 0;
  size_t w = image.vir_width, h = image.vir_height;
  if (video.rotation == 90 || video.rotation == 270)
    std::swap(w, h);
  if (IsRk3588())
    return ((w + 63) / 64) * ((h + 63) / 64) * 32;
  if (type == MPP_VIDEO_CodingHEVC)
    return ((w + 31) / 32) * ((h + 31) / 32) *
           (GetEncoderSoc() == EncoderSoc::Rv1126b ? 20 : 16);
  return ((w + 63) / 64) * ((h + 15) / 16) * 16;
}

int MPPEncoder::PrepareMppExtraBuffer(std::shared_ptr<MediaBuffer> extra_output,
                                      MppBuffer &buffer) {
  if (!extra_output)
    return 0;
#ifndef RKMEDIA_MPP_HAS_MOTION_INFO
  (void)buffer;
  return -ENOTSUP;
#else
  const size_t bytes = MotionBytes(GetConfig().vid_cfg, coding_type);
  if (!bytes)
    return -ENOTSUP;
  if (extra_output->GetValidSize() > extra_output->GetSize())
    return -EINVAL;
  const bool supplied = extra_output->GetSize() || extra_output->GetPtr() ||
                        extra_output->IsHwBuffer();
  if (supplied && extra_output->GetSize() < bytes)
    return -ENOSPC;
  if (supplied && !extra_output->GetPtr() && !extra_output->IsHwBuffer())
    return -EINVAL;

  // Stage CPU output in a DMA buffer, including the empty-buffer request
  // used by VideoEncoderFlow. Import caller-owned DMA memory directly.
  const bool external = extra_output->IsHwBuffer();
  if (external) {
    MppBufferInfo info = {};
    info.type = MPP_BUFFER_TYPE_ION;
    info.fd = extra_output->GetFD();
    info.size = bytes;
    if (mpp_buffer_import(&buffer, &info) || !buffer)
      return -EIO;
  } else if (mpp_buffer_get(nullptr, &buffer, bytes) || !buffer) {
    return -ENOMEM;
  }
  if (mpp_buffer_get_size(buffer) < bytes)
    return -EIO;

  // An exported DMA fd can be read-only even when its owner has a writable
  // mapping. Clear unused motion blocks through the owner's mapping if present.
  const int fd = external ? extra_output->GetFD() : mpp_buffer_get_fd(buffer);
  void *data = external ? extra_output->GetPtr() : mpp_buffer_get_ptr(buffer);
  const bool map_external = external && !data;
  if (map_external) {
    data = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED)
      return -errno;
  }
  if (!data || data == MAP_FAILED)
    return -EIO;
  MediaBuffer scratch(data, bytes, fd);
  scratch.BeginCPUAccess(false);
  memset(data, 0, bytes);
  scratch.EndCPUAccess(false);
  if (map_external)
    munmap(data, bytes);
  return 0;
#endif
}

static int ReleaseMotionBuffer(void *buffer) {
  return mpp_buffer_put(buffer);
}

static void PublishMotion(MediaBuffer &out, MppBuffer &buffer, size_t bytes,
                          int64_t pts, uint32_t flags, bool eof) {
  if (!out.IsHwBuffer()) {
    void *data = mpp_buffer_get_ptr(buffer);
    const int fd = mpp_buffer_get_fd(buffer);
    if (!out.GetPtr()) {
      // The motion buffer has its own reference, independent of the packet.
      out.SetPtr(data);
      out.SetFD(fd);
      out.SetSize(bytes);
      out.SetUserData(buffer, ReleaseMotionBuffer);
      buffer = nullptr;
    } else {
      MediaBuffer scratch(data, bytes, fd);
      scratch.BeginCPUAccess(true);
      memcpy(out.GetPtr(), data, bytes);
      scratch.EndCPUAccess(true);
    }
  }
  out.SetValidSize(bytes);
  out.SetUserFlag(flags);
  out.SetUSTimeStamp(pts);
  out.SetEOF(eof);
}

class MPPPacketContext {
public:
  MPPPacketContext(std::shared_ptr<MPPContext> ctx, MppPacket p)
      : mctx(ctx), packet(p) {}
  ~MPPPacketContext() {
    if (packet)
      mpp_packet_deinit(&packet);
  }

private:
  std::shared_ptr<MPPContext> mctx;
  MppPacket packet;
};

static int __free_mpppacketcontext(void *p) {
  assert(p);
  delete (MPPPacketContext *)p;
  return 0;
}

int MPPEncoder::Process(const std::shared_ptr<MediaBuffer> &input,
                        std::shared_ptr<MediaBuffer> &output,
                        std::shared_ptr<MediaBuffer> extra_output) {
  MppFrame frame = nullptr;
  MppPacket packet = nullptr;
  MppBuffer mv_buf = nullptr;
  size_t motion_bytes = 0;
  size_t packet_len = 0;
  RK_U32 packet_flag = 0;
  RK_U32 out_eof = 0;
  RK_S64 pts = 0;
  std::shared_ptr<MediaBuffer> mdinfo;
  RK_S32 temporal_id = -1;
  Type out_type;

  if (!input)
    return 0;
  if (!output || input == output || input->GetType() != Type::Image ||
      input == extra_output || output == extra_output ||
      input->GetPixelFormat() == PIX_FMT_NONE || !input->IsValid() ||
      input->GetValidSize() > input->GetSize() ||
      (!input->IsHwBuffer() && !input->GetPtr()))
    return -EINVAL;

  // all changes must set before encode and among the same thread
  while (HasChangeReq()) {
    auto change = PeekChange();
    if (change.first && !CheckConfigChange(change))
      return -1;
  }

  // check input buffer.
  MediaConfig &cfg_check = GetConfig();
  ImageBuffer *hw_buffer = static_cast<ImageBuffer *>(input.get());
  if (cfg_check.img_cfg.image_info.width != hw_buffer->GetWidth() ||
      cfg_check.img_cfg.image_info.height != hw_buffer->GetHeight() ||
      cfg_check.img_cfg.image_info.vir_width != hw_buffer->GetVirWidth() ||
      cfg_check.img_cfg.image_info.vir_height != hw_buffer->GetVirHeight()) {
    RKMEDIA_LOGE("The resolution of the input buffer is wrong. check[%d, %d, "
                 "%d, %d], buffer[%d, %d, %d, %d]\n",
                 cfg_check.img_cfg.image_info.width,
                 cfg_check.img_cfg.image_info.height,
                 cfg_check.img_cfg.image_info.vir_width,
                 cfg_check.img_cfg.image_info.vir_height, hw_buffer->GetWidth(),
                 hw_buffer->GetHeight(), hw_buffer->GetVirWidth(),
                 hw_buffer->GetVirHeight());
    return -EINVAL;
  }

  const int input_bytes = CalPixFmtSize(hw_buffer->GetImageInfo());
  if (input_bytes <= 0 || size_t(input_bytes) > input->GetValidSize() ||
      hw_buffer->GetWidth() <= 0 || hw_buffer->GetHeight() <= 0 ||
      hw_buffer->GetWidth() > hw_buffer->GetVirWidth() ||
      hw_buffer->GetHeight() > hw_buffer->GetVirHeight() ||
      hw_buffer->GetPixelFormat() != cfg_check.img_cfg.image_info.pix_fmt)
    return -EINVAL;

  int ret = mpp_frame_init(&frame);
  if (MPP_OK != ret) {
    RKMEDIA_LOGI("mpp_frame_init failed\n");
    goto ENCODE_OUT;
  }

  ret = PrepareMppExtraBuffer(extra_output, mv_buf);
  if (ret) {
    RKMEDIA_LOGI("PrepareMppExtraBuffer failed\n");
    goto ENCODE_OUT;
  }
  if (mv_buf) {
    motion_bytes = MotionBytes(cfg_check.vid_cfg, coding_type);
    if (!extra_output || !motion_bytes ||
        (!extra_output->IsHwBuffer() && !mpp_buffer_get_ptr(mv_buf)) ||
        mpp_buffer_get_size(mv_buf) < motion_bytes ||
        (extra_output->GetPtr() && extra_output->GetSize() < motion_bytes)) {
      ret = -EINVAL;
      goto ENCODE_OUT;
    }
  }

  ret = PrepareMppFrame(input, mdinfo, frame);
  if (ret) {
    RKMEDIA_LOGI("PrepareMppFrame failed\n");
    goto ENCODE_OUT;
  }

  if (output->IsValid()) {
    ret = PrepareMppPacket(output, packet);
    if (ret) {
      RKMEDIA_LOGI("PrepareMppPacket failed\n");
      goto ENCODE_OUT;
    }
  }

  ret = Process(frame, packet, mv_buf);
  if (ret)
    goto ENCODE_OUT;

  if (!packet) {
    RKMEDIA_LOGE("MPP Encoder: no output packet for frame %p\n", frame);
    ret = -EIO;
    goto ENCODE_OUT;
  }

  packet_len = mpp_packet_get_length(packet);
  {
    MppMeta packet_meta = mpp_packet_get_meta(packet);
    if (!packet_meta) {
      ret = -EIO;
      goto ENCODE_OUT;
    }
#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
    // A nonempty packet must acknowledge this frame's exact destination.
    MppBuffer returned = nullptr;
    if (mv_buf && packet_len &&
        (mpp_meta_get_buffer(packet_meta, KEY_MOTION_INFO, &returned) ||
         returned != mv_buf)) {
      ret = -EIO;
      goto ENCODE_OUT;
    }
#endif
    RK_S32 is_intra = 0;
    mpp_meta_get_s32(packet_meta, KEY_OUTPUT_INTRA, &is_intra);
    packet_flag = (is_intra) ? MediaBuffer::kIntra : MediaBuffer::kPredicted;
    mpp_meta_get_s32(packet_meta, KEY_TEMPORAL_ID, &temporal_id);
  }
  out_eof = mpp_packet_get_eos(packet);
  pts = mpp_packet_get_pts(packet);
  if (pts <= 0)
    pts = mpp_packet_get_dts(packet);

  // out fps < in fps ?
  if (packet_len == 0) {
    output->SetValidSize(0);
    if (extra_output)
      extra_output->SetValidSize(0);
    goto ENCODE_OUT;
  }

  // Calculate bit rate statistics.
  if (encoder_sta_en) {
    MediaConfig &cfg = GetConfig();
    int target_fps = cfg.vid_cfg.frame_rate;
    int target_bpsmax = cfg.vid_cfg.bit_rate_max;
    int enable_bps = 1;
    frame_cnt_1s += 1;
    stream_size_1s += packet_len;
    if (target_fps <= 0) {
      target_fps = 30;
      enable_bps = 0;
    }
    // Refresh every second
    if ((frame_cnt_1s % target_fps) == 0) {
      // Calculate the frame rate based on the system time.
      cur_ts = gettimeofday();
      if (last_ts && cur_ts > last_ts)
        encoded_fps = ((float)target_fps / (cur_ts - last_ts)) * 1000000;
      else
        encoded_fps = 0;

      last_ts = cur_ts;
      if (enable_bps) {
        // convert bytes to bits
        encoded_bps = stream_size_1s * 8;
        RKMEDIA_LOGI(
            "MPP ENCODER: bps:%d, actual_bps:%d, fps:%d, actual_fps:%f\n",
            target_bpsmax, encoded_bps, target_fps, encoded_fps);
      } else {
        RKMEDIA_LOGI("MPP ENCODER: fps statistical period:%d, actual_fps:%f\n",
                     target_fps, encoded_fps);
      }

      // reset 1s variable
      stream_size_1s = 0;
      frame_cnt_1s = 0;
    }
  } else if (cur_ts) {
    // clear tmp statistics variable.
    stream_size_1s = 0;
    frame_cnt_1s = 0;
    cur_ts = 0;
    last_ts = 0;
  }

  {
    // Length starts at the current position. MPP may reserve headroom.
    void *base = mpp_packet_get_data(packet);
    void *pos = mpp_packet_get_pos(packet);
    if (!pos)
      pos = base;
    const size_t size = mpp_packet_get_size(packet);
    const uintptr_t offset = uintptr_t(pos) - uintptr_t(base);
    if (!base || offset > size || packet_len > size - offset) {
      ret = -EIO;
      goto ENCODE_OUT;
    }
    if (output->IsValid()) {
      if (packet_len > output->GetSize()) {
        ret = -ENOSPC;
        goto ENCODE_OUT;
      }
      output->BeginCPUAccess(false);
      memmove(output->GetPtr(), pos, packet_len);
      output->EndCPUAccess(false);
    } else {
      MPPPacketContext *ctx = new (std::nothrow) MPPPacketContext(mpp_ctx, packet);
      if (!ctx) {
        ret = -ENOMEM;
        goto ENCODE_OUT;
      }
      MppBuffer backing = mpp_packet_get_buffer(packet);
      output->SetFD(backing ? mpp_buffer_get_fd(backing) : -1);
      output->SetPtr(pos);
      output->SetSize(packet_len);
      output->SetUserData(ctx, __free_mpppacketcontext);
      packet = nullptr;
    }
  }
  output->SetValidSize(packet_len);
  output->SetUserFlag(packet_flag | output_mb_flags);
  output->SetTsvcLevel(temporal_id);
  output->SetUSTimeStamp(pts);
  output->SetEOF(out_eof ? true : false);
  out_type = output->GetType();
  if (out_type == Type::Image) {
    auto out_img = std::static_pointer_cast<ImageBuffer>(output);
    auto &info = out_img->GetImageInfo();
    const auto &in_cfg = GetConfig();
    info = (coding_type == MPP_VIDEO_CodingMJPEG)
               ? in_cfg.img_cfg.image_info
               : in_cfg.vid_cfg.image_cfg.image_info;
    // info.pix_fmt = codec_type;
  } else {
    output->SetType(Type::Video);
  }

  if (mv_buf)
    PublishMotion(*extra_output, mv_buf, motion_bytes, pts, packet_flag,
                  out_eof != 0);

ENCODE_OUT:
  if (frame)
    mpp_frame_deinit(&frame);
  if (packet)
    mpp_packet_deinit(&packet);
  if (mv_buf)
    mpp_buffer_put(mv_buf);

  return ret;
}

int MPPEncoder::Process(MppFrame frame, MppPacket &packet, MppBuffer &mv_buf) {
  MppCtx ctx = mpp_ctx->ctx;
  MppApi *mpi = mpp_ctx->mpi;

  if (mv_buf) {
#ifdef RKMEDIA_MPP_HAS_MOTION_INFO
    MppMeta meta = mpp_frame_get_meta(frame);
    if (!meta || mpp_meta_set_buffer(meta, KEY_MOTION_INFO, mv_buf))
      return -EIO;
#else
    return -ENOTSUP;
#endif
  }

  int ret = mpi->encode_put_frame(ctx, frame);
  if (ret) {
    RKMEDIA_LOGI("mpp encode put frame failed\n");
    return -1;
  }

  // Keep the virtual preparation hook compatible with implementations
  // that return a packet. Never overwrite an owned reference.
  if (packet)
    mpp_packet_deinit(&packet);
  ret = mpi->encode_get_packet(ctx, &packet);
  if (ret) {
    RKMEDIA_LOGI("mpp encode get packet failed\n");
    return -1;
  }

  return 0;
}

int MPPEncoder::SendInput(const std::shared_ptr<MediaBuffer> &) {
  errno = ENOSYS;
  return -1;
}
std::shared_ptr<MediaBuffer> MPPEncoder::FetchOutput() {
  errno = ENOSYS;
  return nullptr;
}

int MPPEncoder::EncodeControl(int cmd, void *param) {
  MpiCmd mpi_cmd = (MpiCmd)cmd;
  int ret = mpp_ctx->mpi->control(mpp_ctx->ctx, mpi_cmd, (MppParam)param);

  if (ret) {
    RKMEDIA_LOGI("mpp control cmd 0x%08x param %p failed\n", cmd, param);
    return ret;
  }

  return 0;
}

void MPPEncoder::QueryChange(uint32_t change, void *value, int32_t size) {
  if (!value || !size) {
    RKMEDIA_LOGE("MPP ENCODER: %s invalid argument!\n", __func__);
    return;
  }
  switch (change) {
  case VideoEncoder::kMoveDetectionFlow:
    if (size < (int)sizeof(int32_t)) {
      RKMEDIA_LOGE("MPP ENCODER: %s change:[%d], size invalid!\n", __func__,
                   VideoEncoder::kMoveDetectionFlow);
      return;
    }
    if (rc_api_brief_name == "smart")
      *((int32_t *)value) = 1;
    else
      *((int32_t *)value) = 0;
    break;
  default:
    RKMEDIA_LOGW("MPP ENCODER: %s change:[%d] not support!\n", __func__,
                 change);
  }
}

void MPPEncoder::set_statistics_switch(bool value) {
  RKMEDIA_LOGI("[INFO] MPP ENCODER %s statistics\n",
               value ? "enable" : "disable");
  encoder_sta_en = value;
}

int MPPEncoder::get_statistics_bps() {
  if (!encoder_sta_en)
    RKMEDIA_LOGI("[WARN] MPP ENCODER statistics should enable first!\n");
  return encoded_bps;
}

int MPPEncoder::get_statistics_fps() {
  if (!encoder_sta_en)
    RKMEDIA_LOGI("[WARN] MPP ENCODER statistics should enable first!\n");
  return encoded_fps;
}

#ifdef MPP_SUPPORT_HW_OSD

int MPPEncoder::OsdPaletteSet(uint32_t *ptl_data) {
  if (!ptl_data)
    return -1;

  RKMEDIA_LOGD("MPP Encoder: setting yuva palette...\n");
  MppCtx ctx = mpp_ctx->ctx;
  MppApi *mpi = mpp_ctx->mpi;
  MppEncOSDPltCfg osd_plt_cfg = {};
  MppEncOSDPlt osd_plt;

  // TODO rgba plt to yuva plt.
  for (int k = 0; k < 256; k++)
    osd_plt.data[k].val = *(ptl_data + k);

  osd_plt_cfg.change = MPP_ENC_OSD_PLT_CFG_CHANGE_ALL;
  osd_plt_cfg.type = MPP_ENC_OSD_PLT_TYPE_USERDEF;
  osd_plt_cfg.plt = &osd_plt;

  int ret = mpi->control(ctx, MPP_ENC_SET_OSD_PLT_CFG, &osd_plt_cfg);
  if (ret)
    RKMEDIA_LOGE("MPP Encoder: set osd plt failed ret %d\n", ret);

  return ret;
}

int MPPEncoder::OsdRegionSet(OsdRegionData *rdata) {
  if (!rdata || rdata->region_id >= OSD_REGIONS_CNT)
    return -EINVAL;
  auto &slot = osd_data2.region[rdata->region_id];
  auto next = slot;
  if (!rdata->enable) {
    next = {};
  } else {
    // MPP consumes one palette index per pixel in complete 16x16 blocks.
    // Rounding up dimensions would read past the caller's bitmap.
    const auto &r = *rdata;
    if (!r.buffer || !r.width || !r.height || r.width % 16 || r.height % 16 ||
        r.width > 4096 || r.height > 4096 || r.pos_x > 4096 || r.pos_y > 4096)
      return -EINVAL;
    int width, height;
    GetRoiDimensions(GetConfig().vid_cfg, width, height);
    const uint32_t x = UPALIGNTO16(r.pos_x);
    const uint32_t y = UPALIGNTO16(r.pos_y);
    if (width <= 0 || height <= 0 ||
        x + r.width > uint32_t(width) || y + r.height > uint32_t(height))
      return -EINVAL;
    next.enable = 1;
    next.inverse = r.inverse;
    next.start_mb_x = x / 16;
    next.start_mb_y = y / 16;
    next.num_mb_x = r.width / 16;
    next.num_mb_y = r.height / 16;
    next.buf_offset = 0;
    const size_t size = size_t(r.width) * r.height;
    if (!slot.buf || mpp_buffer_get_size(slot.buf) < size) {
      next.buf = nullptr;
      if (mpp_buffer_get(osd_buf_grp, &next.buf, size) || !next.buf) {
        if (next.buf)
          mpp_buffer_put(next.buf);
        return -ENOMEM;
      }
    }
    void *ptr = mpp_buffer_get_ptr(next.buf);
    if (!ptr || mpp_buffer_get_size(next.buf) < size) {
      if (slot.buf != next.buf)
        mpp_buffer_put(next.buf);
      return -EIO;
    }
    MediaBuffer pixels(ptr, size, mpp_buffer_get_fd(next.buf));
    pixels.BeginCPUAccess(false);
    memmove(ptr, r.buffer, size);
    pixels.EndCPUAccess(false);
  }

  // Publish only after allocation and mapping have succeeded.
  MppBuffer old = slot.buf;
  slot = next;
  if (old && old != slot.buf)
    mpp_buffer_put(old);
  osd_data2.num_region = 0;
  for (int i = 0; i < OSD_REGIONS_CNT; ++i)
    if (osd_data2.region[i].enable)
      osd_data2.num_region = i + 1;
  return 0;
}

int MPPEncoder::OsdRegionGet(OsdRegionData *rdata) {
  if (!rdata || rdata->region_id >= OSD_REGIONS_CNT)
    return -EINVAL;
  const auto id = rdata->region_id;
  const auto &slot = osd_data2.region[id];
  OsdRegionData result = {};
  result.region_id = id;
  result.region_type = REGION_TYPE_OVERLAY;
  if (slot.enable) {
    result.enable = 1;
    result.inverse = slot.inverse;
    result.pos_x = slot.start_mb_x * 16;
    result.pos_y = slot.start_mb_y * 16;
    result.width = slot.num_mb_x * 16;
    result.height = slot.num_mb_y * 16;
    if (rdata->buffer) {
      const size_t size = size_t(result.width) * result.height;
      if (uint64_t(rdata->width) * rdata->height < size)
        return -ENOSPC;
      void *ptr = mpp_buffer_get_ptr(slot.buf);
      if (!ptr || mpp_buffer_get_size(slot.buf) < size)
        return -EIO;
      MediaBuffer pixels(ptr, size, mpp_buffer_get_fd(slot.buf));
      pixels.BeginCPUAccess(true);
      memmove(rdata->buffer, ptr, size);
      pixels.EndCPUAccess(true);
      result.buffer = rdata->buffer;
    }
  }
  *rdata = result;
  return 0;
}
#endif // MPP_SUPPORT_HW_OSD

#ifdef RGA_OSD_ENABLE
#ifdef RKMEDIA_RGA_HAS_IM2D
// RGA3 cannot fill NV12 directly and has a minimum input width. Prepare
// the mask once per configuration change, including transparent padding.
// The hardware still blends each frame, preserving pixels outside the ROI.
static int PrepareEncoderTile(const OsdRegionData &r, int rotation,
                              int frame_width, RgaOsdData &tile) {
  const uint32_t width = std::max<uint32_t>(tile.width, kRga3TileWidth);
  if (width > uint32_t(frame_width) ||
      uint64_t(width) * tile.height > INT_MAX / 4)
    return -EINVAL;
  const uint32_t x = std::min(tile.pos_x, frame_width - width);
  const size_t size = size_t(width) * tile.height * 4;
  tile.data = MediaBuffer::Alloc(size, MediaBuffer::MemType::MEM_HARD_WARE);
  if (!tile.data || !tile.data->GetPtr() || !tile.data->IsHwBuffer() ||
      tile.data->GetSize() < size)
    return -ENOMEM;

  tile.data->BeginCPUAccess(false);
  auto dst = static_cast<uint32_t *>(tile.data->GetPtr());
  if (width != tile.width)
    memset(dst, 0, size);
  for (uint32_t j = 0; j < tile.height; ++j) {
    auto line = dst + size_t(j) * width + (tile.pos_x - x);
    if (r.region_type == REGION_TYPE_COVER_EX) {
      std::fill_n(line, tile.width, r.cover_color | 0xff000000u);
    } else if (!rotation) {
      memcpy(line, r.buffer + size_t(j) * r.width * 4, size_t(r.width) * 4);
    } else {
      // A narrow source or target also cannot be submitted to imrotate.
      for (uint32_t i = 0; i < tile.width; ++i) {
        const uint32_t u = rotation == 90 ? r.width - 1 - j
                         : rotation == 180 ? r.width - 1 - i : j;
        const uint32_t v = rotation == 90 ? i
                         : rotation == 180 ? r.height - 1 - j
                                           : r.height - 1 - i;
        memcpy(line + i, r.buffer + (size_t(v) * r.width + u) * 4, 4);
      }
    }
  }
  tile.data->EndCPUAccess(false);
  tile.data->SetValidSize(size);
  tile.pos_x = x;
  tile.width = width;
  tile.region_type = REGION_TYPE_OVERLAY_EX;
  return 0;
}
#endif

int MPPEncoder::RgaOsdRegionSet(OsdRegionData *rdata, VideoConfig &vfg) {
  if (!rdata || rdata->region_id >= OSD_REGIONS_CNT)
    return -EINVAL;
  auto &slot = rga_osd_data[rdata->region_id];
  if (!rdata->enable) {
    if (slot.enable)
      --rga_osd_cnt;
    slot = {};
    return 0;
  }
  const auto &r = *rdata;
  const auto &image = vfg.image_cfg.image_info;
  const auto &crop = vfg.image_cfg.rect_info;
  const int width = crop.w ? crop.w : image.width;
  const int height = crop.h ? crop.h : image.height;
  const bool quarter_turn = vfg.rotation == 90 || vfg.rotation == 270;
  if (image.width <= 0 || image.height <= 0 || width <= 0 || height <= 0 ||
      crop.x < 0 || crop.y < 0 ||
      crop.x > image.width - width || crop.y > image.height - height ||
      !r.width || !r.height ||
      uint64_t(r.pos_x) + r.width > uint32_t(quarter_turn ? height : width) ||
      uint64_t(r.pos_y) + r.height > uint32_t(quarter_turn ? width : height))
    return -EINVAL;

  RgaOsdData next = {};
  next.width = quarter_turn ? r.height : r.width;
  next.height = quarter_turn ? r.width : r.height;
  next.enable = 1;
  next.inverse = r.inverse;
  next.region_type = r.region_type;
  next.cover_color = r.cover_color;

  // Map output coordinates back to the unrotated source crop.
  IM_USAGE usage = {};
  switch (vfg.rotation) {
  case 0:
    next.pos_x = r.pos_x;
    next.pos_y = r.pos_y;
    break;
  case 90:
    next.pos_x = r.pos_y;
    next.pos_y = height - r.width - r.pos_x;
    usage = IM_HAL_TRANSFORM_ROT_270;
    break;
  case 180:
    next.pos_x = width - r.width - r.pos_x;
    next.pos_y = height - r.height - r.pos_y;
    usage = IM_HAL_TRANSFORM_ROT_180;
    break;
  case 270:
    next.pos_x = width - r.height - r.pos_y;
    next.pos_y = r.pos_x;
    usage = IM_HAL_TRANSFORM_ROT_90;
    break;
  default:
    return -EINVAL;
  }
  next.pos_x += crop.x;
  next.pos_y += crop.y;
#ifdef RKMEDIA_RGA_HAS_IM2D
  if (IsRk3588() && image.pix_fmt == PIX_FMT_NV12 &&
      image.width >= kRga3TileWidth &&
      (r.region_type == REGION_TYPE_COVER_EX ||
       (r.region_type == REGION_TYPE_OVERLAY_EX && r.buffer &&
        (next.width < kRga3TileWidth || r.width < kRga3TileWidth)))) {
    const int ret = PrepareEncoderTile(r, vfg.rotation, image.width, next);
    if (ret)
      return ret;
  } else
#endif
  if (r.region_type == REGION_TYPE_OVERLAY_EX) {
    if (!r.buffer || uint64_t(r.width) * r.height > INT_MAX / 4)
      return -EINVAL;
    const size_t size = size_t(r.width) * r.height * 4;
    next.data = MediaBuffer::Alloc(size, MediaBuffer::MemType::MEM_HARD_WARE);
    if (!next.data || !next.data->GetPtr() || !next.data->IsHwBuffer() ||
        next.data->GetSize() < size)
      return -ENOMEM;
    if (!vfg.rotation) {
      next.data->BeginCPUAccess(false);
      memcpy(next.data->GetPtr(), r.buffer, size);
      next.data->EndCPUAccess(false);
    } else {
      auto src = wrapbuffer_virtualaddr(r.buffer, r.width, r.height,
                                        RK_FORMAT_BGRA_8888);
      auto dst = wrapbuffer_fd(next.data->GetFD(), next.width, next.height,
                               RK_FORMAT_BGRA_8888);
      if (imrotate(src, dst, usage) != IM_STATUS_SUCCESS)
        return -EIO;
    }
    next.data->SetValidSize(size);
  } else if (r.region_type != REGION_TYPE_COVER_EX) {
    return -EINVAL;
  }
  if (!slot.enable)
    ++rga_osd_cnt;
  slot = std::move(next);
  return 0;
}

static uint32_t ARGBTOABGR(uint32_t color) {
  return (color & 0xff00ff00u) | ((color & 0xffu) << 16) |
         ((color >> 16) & 0xffu);
}

int MPPEncoder::RgaOsdRegionProcess(ImageBuffer *hw_buffer) {
  rga_buffer_t pat;
  rga_buffer_t src;
  IM_STATUS STATUS;

  if (!hw_buffer)
    return -EINVAL;
  const auto &image = hw_buffer->GetImageInfo();
  const int fmt = get_rga_format(image.pix_fmt);
  const int size = CalPixFmtSize(image);
  if (fmt < 0 || size <= 0 || image.width <= 0 || image.height <= 0 ||
      image.width > image.vir_width || image.height > image.vir_height ||
      size_t(size) > hw_buffer->GetValidSize() ||
      hw_buffer->GetValidSize() > hw_buffer->GetSize() ||
      (!hw_buffer->IsHwBuffer() && !hw_buffer->GetPtr()))
    return -EINVAL;
  // The resolution may have changed since the regions were configured.
  // Validate all regions before the first write.
  for (const auto &region : rga_osd_data) {
    if (region.enable &&
        (uint64_t(region.pos_x) + region.width > uint32_t(image.width) ||
         uint64_t(region.pos_y) + region.height > uint32_t(image.height) ||
         (region.region_type == REGION_TYPE_OVERLAY_EX && !region.data)))
      return -EINVAL;
  }
  src = hw_buffer->IsHwBuffer()
            ? wrapbuffer_fd_t(hw_buffer->GetFD(), image.width, image.height,
                              image.vir_width, image.vir_height, fmt)
            : wrapbuffer_virtualaddr_t(hw_buffer->GetPtr(), image.width,
                                       image.height, image.vir_width,
                                       image.vir_height, fmt);
  for (int i = 0; i < OSD_REGIONS_CNT; i++) {
    if (!rga_osd_data[i].enable)
      continue;
#ifdef RKMEDIA_RGA_HAS_IM2D
    const auto &region = rga_osd_data[i];
    if (IsRk3588() && image.pix_fmt == PIX_FMT_NV12 &&
        region.region_type == REGION_TYPE_OVERLAY_EX) {
      const ImageRect area = {int(region.pos_x), int(region.pos_y),
                              int(region.width), int(region.height)};
      const OsdInfo overlay = {0, 0, area.w, area.h, region.data->GetPtr(),
                               PIX_FMT_ARGB8888, 1};
      const int ret = DrawRegion(hw_buffer, area, 0, &overlay, false,
                                 region.data->GetFD());
      if (ret)
        return ret;
      continue;
    }
#endif
    im_rect src_rect = {(int)rga_osd_data[i].pos_x, (int)rga_osd_data[i].pos_y,
                        (int)rga_osd_data[i].width,
                        (int)rga_osd_data[i].height};

    if (rga_osd_data[i].region_type == REGION_TYPE_OVERLAY_EX) {
      pat = wrapbuffer_fd(rga_osd_data[i].data->GetFD(), rga_osd_data[i].width,
                          rga_osd_data[i].height, RK_FORMAT_BGRA_8888);
      im_rect pat_rect = {0, 0, (int)rga_osd_data[i].width,
                          (int)rga_osd_data[i].height};
      STATUS = improcess(src, src, pat, src_rect, src_rect, pat_rect,
                         IM_ALPHA_BLEND_DST_OVER);
      if (STATUS != IM_STATUS_SUCCESS) {
        RKMEDIA_LOGE("MPP Encoder[OSD EX]: do overlay failed!\n");
        return -EIO;
      }
    } else if (rga_osd_data[i].region_type == REGION_TYPE_COVER_EX) {
      STATUS = imfill(src, src_rect, ARGBTOABGR(rga_osd_data[i].cover_color));
      if (STATUS != IM_STATUS_SUCCESS) {
        RKMEDIA_LOGE("MPP Encoder[OSD EX]: do cover failed!\n");
        return -EIO;
      }
    }
  }

  return 0;
}
#endif // RGA_OSD_ENABLE

int MPPEncoder::RoiUpdateRegions(EncROIRegion *regions, int region_cnt) {
  if (region_cnt < 0 || region_cnt > 8 || (!regions && region_cnt))
    return -EINVAL;
  int width, height;
  GetRoiDimensions(GetConfig().vid_cfg, width, height);

  MppEncROIRegion *next = nullptr;
  if (region_cnt) {
    for (int i = 0; i < region_cnt; ++i) {
      const auto &r = regions[i];
      if (!r.w || !r.h || r.x + r.w > width || r.y + r.h > height ||
          r.intra > 1 || r.abs_qp_en > 1 || r.qp_area_idx > 7 ||
          r.area_map_en > 1 || r.quality < (r.abs_qp_en ? 0 : -51) ||
          r.quality > 51)
        return -EINVAL;
    }
    next = static_cast<MppEncROIRegion *>(calloc(region_cnt, sizeof(*next)));
    if (!next)
      return -ENOMEM;
    for (int i = 0; i < region_cnt; ++i) {
      // Preserve pixel coordinates until the backend maps them to blocks.
      const auto &r = regions[i];
      next[i].x = r.x;
      next[i].y = r.y;
      next[i].w = r.w;
      next[i].h = r.h;
      next[i].intra = r.intra;
      next[i].quality = r.quality;
      next[i].abs_qp_en = r.abs_qp_en;
      next[i].qp_area_idx = r.qp_area_idx;
      next[i].area_map_en = r.area_map_en;
    }
  }
  free(roi_cfg.regions);
  roi_cfg.regions = next;
  roi_cfg.number = region_cnt;
  if (mpp_ctx)
    mpp_ctx->roi_map.reset();
  return 0;
}

int MPPEncoder::SetUserData(const char *data, uint16_t len) {
  uint16_t valid_size = len;

  if (!data && len) {
    RKMEDIA_LOGE("Mpp Encoder: invalid userdata!\n");
    return -1;
  }

  if (valid_size > MPP_ENCODER_USERDATA_MAX_SIZE) {
    valid_size = MPP_ENCODER_USERDATA_MAX_SIZE;
    RKMEDIA_LOGW("Mpp Encoder: UserData exceeds maximum length(%d),"
                 "Reset to %d\n",
                 valid_size, valid_size);
  }

  if (valid_size)
    memcpy(userdata, data, valid_size);

  userdata_len = valid_size;
  return 0;
}

void MPPEncoder::ClearUserData() { userdata_len = 0; }

void MPPEncoder::RestartUserData() { userdata_frame_id = 0; }

void MPPEncoder::EnableUserDataAllFrame(bool value) {
  userdata_all_frame_en = value ? 1 : 0;
}

} // namespace easymedia
