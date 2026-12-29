// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "ffmpeg_vid_encoder.h"

#include "buffer.h"
#include "encoder.h"
#include "ffmpeg_utils.h"
#include "image.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_VENC

extern "C" {
#define __STDC_CONSTANT_MACROS
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace easymedia {

FFMpegVideoEncoder::FFMpegVideoEncoder(const char *param)
    : CodecId_(AV_CODEC_ID_NONE), Codec_(nullptr), Context_(nullptr),
      frame(nullptr) {
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_OUTPUTDATATYPE, OutputType_));
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_NAME, CodecName_));
  parse_media_param_match(param, params, req_list);
}

FFMpegVideoEncoder::~FFMpegVideoEncoder() {
  avcodec_free_context(&Context_);
  av_frame_free(&frame);
}

bool FFMpegVideoEncoder::InitConfig(const MediaConfig &cfg) {
  GetConfig().vid_cfg = cfg.vid_cfg;
  GetConfig().type = Type::Video;

  Context_->pix_fmt =
      PixFmtToAVPixFmt(cfg.vid_cfg.image_cfg.image_info.pix_fmt);
  Context_->width = cfg.vid_cfg.image_cfg.image_info.width;
  Context_->height = cfg.vid_cfg.image_cfg.image_info.height;

  Context_->profile = cfg.vid_cfg.profile;
  Context_->level = cfg.vid_cfg.level;

  Context_->bit_rate = cfg.vid_cfg.bit_rate;
  if (cfg.vid_cfg.rc_mode && !strncmp("cbr", cfg.vid_cfg.rc_mode, 3)) {
    Context_->rc_max_rate = cfg.vid_cfg.bit_rate;
    Context_->rc_min_rate = cfg.vid_cfg.bit_rate;
  }
  if (cfg.vid_cfg.frame_rate <= 0)
    return false;
  const int den = cfg.vid_cfg.frame_rate_den > 0 ? cfg.vid_cfg.frame_rate_den : 1;
  Context_->time_base = AVRational{den, cfg.vid_cfg.frame_rate};
  Context_->framerate = AVRational{cfg.vid_cfg.frame_rate, den};
  Context_->gop_size = cfg.vid_cfg.gop_size;
  Context_->max_b_frames = 2;

  Context_->qmax = cfg.vid_cfg.qp_max;
  Context_->qmin = cfg.vid_cfg.qp_min;
  Context_->max_qdiff = cfg.vid_cfg.qp_step;
  // Context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

  if (avcodec_open2(Context_, Codec_, NULL) < 0) {
    fprintf(stderr, "Codec cannot found\n");
    return false;
  }

  frame = av_frame_alloc();
  if (!frame)
    return false;

  frame->format = Context_->pix_fmt;
  frame->width = Context_->width;
  frame->height = Context_->height;

  return true;
}

bool FFMpegVideoEncoder::Init() {
  if (OutputType_.empty()) {
    RKMEDIA_LOGI("missing %s\n", KEY_OUTPUTDATATYPE);
    return false;
  }
  codec_type = StringToCodecType(OutputType_.c_str());
  if (!CodecName_.empty()) {
    if (CodecName_ == "h264_rkmpp") {
      RKMEDIA_LOGI(
          "EasyMedia using FFmpeg rkmpp hwaccel api is not implemented yet");
      return false;
    }
    Codec_ = avcodec_find_encoder_by_name(CodecName_.c_str());
  } else {
    CodecId_ = CodecTypeToAVCodecID(codec_type);
    Codec_ = avcodec_find_encoder(CodecId_);
  }
  if (!Codec_) {
    RKMEDIA_LOGI(
        "Fail to find ffmpeg codec, request codec name=%s, or format=%s\n",
        CodecName_.c_str(), OutputType_.c_str());
    return false;
  }
  Context_ = avcodec_alloc_context3(Codec_);
  if (!Context_) {
    RKMEDIA_LOGI("Fail to avcodec_alloc_context3\n");
    return false;
  }

  return true;
}

int FFMpegVideoEncoder::Process(const std::shared_ptr<MediaBuffer> &input,
                                std::shared_ptr<MediaBuffer> &output,
                                std::shared_ptr<MediaBuffer> extra_output) {
  UNUSED(input);
  UNUSED(output);
  UNUSED(extra_output);
  return -1;
}

int FFMpegVideoEncoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  if (!input || !input->IsValid())
    return avcodec_send_frame(Context_, nullptr);

  const auto &info = GetConfig().vid_cfg.image_cfg.image_info;
  const int width = info.vir_width > 0 ? info.vir_width : info.width;
  const int height = info.vir_height > 0 ? info.vir_height : info.height;
  if (!input->GetPtr() || width < info.width || height < info.height)
    return -EINVAL;

  // FFmpeg derives plane offsets and strides for packed, planar and NV12
  // inputs from the storage dimensions. Keep the visible frame unchanged.
  const int bytes = av_image_get_buffer_size(Context_->pix_fmt, width, height, 1);
  if (bytes <= 0 || static_cast<size_t>(bytes) > input->GetSize() ||
      static_cast<size_t>(bytes) > input->GetValidSize())
    return -EINVAL;
  int ret = av_image_fill_arrays(frame->data, frame->linesize,
                                 static_cast<uint8_t *>(input->GetPtr()),
                                 Context_->pix_fmt, width, height, 1);
  if (ret < 0)
    return ret;
  frame->pts = input->GetUSTimeStamp();
  input->BeginCPUAccess(true);
  ret = avcodec_send_frame(Context_, frame);
  input->EndCPUAccess(true);
  return ret;
}

std::shared_ptr<MediaBuffer> FFMpegVideoEncoder::FetchOutput() {
  auto packet = std::shared_ptr<AVPacket>(av_packet_alloc(), [](AVPacket *pkt) {
    av_packet_free(&pkt);
  });
  if (!packet)
    return nullptr;
  int ret = avcodec_receive_packet(Context_, packet.get());
  if (ret == AVERROR_EOF) {
    auto eos = std::make_shared<MediaBuffer>();
    eos->SetEOF(true);
    return eos;
  }
  if (ret < 0) {
    errno = ret == AVERROR(EAGAIN) ? EAGAIN : EFAULT;
    return nullptr;
  }

  auto buffer = std::make_shared<MediaBuffer>(packet->data, packet->size);
  buffer->SetUserData(packet);
  buffer->SetValidSize(packet->size);
  buffer->SetUSTimeStamp(packet->pts);
  buffer->SetUserFlag((packet->flags & AV_PKT_FLAG_KEY) ? MediaBuffer::kIntra
                                                         : MediaBuffer::kPredicted);
  return buffer;
}

bool FFMpegVideoEncoder::CheckConfigChange(
    std::pair<uint32_t, std::shared_ptr<ParameterBuffer>>) {
  return true;
}
int FFMpegVideoEncoder::EncodeControl(int cmd, void *param) {
  UNUSED(cmd);
  UNUSED(param);
  return -1;
}

DEFINE_VIDEO_ENCODER_FACTORY(FFMpegVideoEncoder)
const char *FACTORY(FFMpegVideoEncoder)::ExpectedInputDataType() {
  return nullptr;
}
const char *FACTORY(FFMpegVideoEncoder)::OutPutDataType() { return VIDEO_H264; }

} // namespace easymedia
