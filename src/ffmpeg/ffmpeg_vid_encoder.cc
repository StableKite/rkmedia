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
  std::lock_guard<std::mutex> guard(codec_mutex);
  if (!Codec_ || (cfg.type != Type::Video && cfg.type != Type::Image))
    return false;
  const bool still = cfg.type == Type::Image;
  if (still && CodecId_ != AV_CODEC_ID_MJPEG)
    return false;
  VideoConfig v = {};
  if (still) {
    v.image_cfg = cfg.img_cfg;
    v.frame_rate = 1;
    v.frame_rate_den = 1;
  } else {
    v = cfg.vid_cfg;
  }
  const auto &info = v.image_cfg.image_info;
  const auto format = PixFmtToAVPixFmt(info.pix_fmt);
  if (format == AV_PIX_FMT_NONE || info.width <= 0 || info.height <= 0 ||
      (info.vir_width && info.vir_width < info.width) ||
      (info.vir_height && info.vir_height < info.height) ||
      v.frame_rate <= 0 || v.frame_rate_den < 0 || v.bit_rate < 0 ||
      v.gop_size < 0 || (CodecId_ == AV_CODEC_ID_MJPEG &&
                         (v.image_cfg.qfactor < 0 || v.image_cfg.qfactor > 99)) ||
      av_image_get_buffer_size(format, info.vir_width ? info.vir_width : info.width,
                               info.vir_height ? info.vir_height : info.height,
                               1) <= 0)
    return false;

  // Open a replacement before retiring the current stream. A rejected
  // configuration must leave the current codec and buffered packets intact.
  auto release = [](AVCodecContext *ctx) { avcodec_free_context(&ctx); };
  std::unique_ptr<AVCodecContext, decltype(release)> next(
      avcodec_alloc_context3(Codec_), release);
  if (!next)
    return false;
  next->pix_fmt = format;
  next->width = info.width;
  next->height = info.height;
  const int den = v.frame_rate_den ? v.frame_rate_den : 1;
  next->time_base = AVRational{den, v.frame_rate};
  next->framerate = AVRational{v.frame_rate, den};
  next->bit_rate = v.bit_rate;
  if (v.rc_mode && !strcmp("cbr", v.rc_mode)) {
    next->rc_max_rate = v.bit_rate;
    next->rc_min_rate = v.bit_rate;
  }
  if (CodecId_ == AV_CODEC_ID_MJPEG) {
    next->color_range = AVCOL_RANGE_JPEG;
    if (v.image_cfg.qfactor > 0) {
      next->flags |= AV_CODEC_FLAG_QSCALE;
      next->global_quality =
          FF_QP2LAMBDA * (31 - (v.image_cfg.qfactor - 1) * 29 / 98);
    }
  } else {
    if (v.profile > 0)
      next->profile = v.profile;
    if (v.level > 0)
      next->level = v.level;
    next->gop_size = v.gop_size;
    next->max_b_frames = strstr(Codec_->name, "_rkmpp") ? 0 : 2;
    if (v.qp_max > 0)
      next->qmax = v.qp_max;
    next->qmin = v.qp_min;
    if (v.qp_step > 0)
      next->max_qdiff = v.qp_step;
  }
  if (avcodec_open2(next.get(), Codec_, nullptr) < 0)
    return false;
  if (!frame)
    frame = av_frame_alloc();
  if (!frame)
    return false;

  std::string new_mode = v.rc_mode ? v.rc_mode : "";
  std::string new_quality = v.rc_quality ? v.rc_quality : "";
  mode.swap(new_mode);
  quality.swap(new_quality);
  avcodec_free_context(&Context_);
  Context_ = next.release();
  av_frame_unref(frame);
  frame->format = Context_->pix_fmt;
  frame->width = Context_->width;
  frame->height = Context_->height;
  frame->color_range = Context_->color_range;
  frame->quality = Context_->global_quality;
  GetConfig() = cfg;
  if (!still) {
    GetConfig().vid_cfg.rc_mode = mode.empty() ? nullptr : mode.c_str();
    GetConfig().vid_cfg.rc_quality = quality.empty() ? nullptr : quality.c_str();
    GetConfig().vid_cfg.image_cfg.codec_type = codec_type;
  }
  timestamps.clear();
  next_pts = 0;
  flush_requested = draining = finished = false;
  return true;
}

bool FFMpegVideoEncoder::Init() {
  std::lock_guard<std::mutex> guard(codec_mutex);
  if (Codec_)
    return true;
  if (OutputType_.empty())
    return false;
  codec_type = StringToCodecType(OutputType_.c_str());
  CodecId_ = CodecTypeToAVCodecID(codec_type);
  if (CodecId_ == AV_CODEC_ID_NONE)
    return false;
  const auto *codec = CodecName_.empty()
                          ? avcodec_find_encoder(CodecId_)
                          : avcodec_find_encoder_by_name(CodecName_.c_str());
  if (!codec || codec->type != AVMEDIA_TYPE_VIDEO || codec->id != CodecId_)
    return false;
  Codec_ = codec;
  return true;
}

int FFMpegVideoEncoder::Process(const std::shared_ptr<MediaBuffer> &input,
                                std::shared_ptr<MediaBuffer> &output,
                                std::shared_ptr<MediaBuffer> extra_output) {
  if (extra_output)
    return -ENOTSUP;
  const int status = SendInput(input);
  if (status)
    return status;
  auto packet = FetchOutput();
  if (!packet) {
    if (errno != EAGAIN)
      return errno ? -errno : -ENODATA;
    // A delayed encoder accepted this frame but has no output yet.
    packet = std::make_shared<MediaBuffer>();
  }
  output = std::move(packet);
  return 0;
}

int FFMpegVideoEncoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  std::lock_guard<std::mutex> guard(codec_mutex);
  if (!Context_ || !frame)
    return -EINVAL;
  const size_t size = input ? input->GetValidSize() : 0;
  if (flush_requested || finished)
    return size ? AVERROR_EOF : 0;
  if (!size) {
    flush_requested = true;
    return 0;
  }
  const auto &cfg = GetConfig();
  const auto &info = cfg.type == Type::Image ? cfg.img_cfg.image_info
                                            : cfg.vid_cfg.image_cfg.image_info;
  int width = info.vir_width ? info.vir_width : info.width;
  int height = info.vir_height ? info.vir_height : info.height;
  if (input->GetPixelFormat() != PIX_FMT_NONE) {
    if (input->GetType() != Type::Image || input->GetPixelFormat() != info.pix_fmt)
      return -EINVAL;
    const auto &image = std::static_pointer_cast<ImageBuffer>(input)->GetImageInfo();
    if (image.width != Context_->width || image.height != Context_->height)
      return -EINVAL;
    width = image.vir_width ? image.vir_width : image.width;
    height = image.vir_height ? image.vir_height : image.height;
  }
  if (!input->GetPtr() || size > input->GetSize() || next_pts == INT64_MAX ||
      width < Context_->width || height < Context_->height)
    return -EINVAL;

  // Plane offsets use storage dimensions, while the encoder sees the crop.
  const int bytes = av_image_get_buffer_size(Context_->pix_fmt, width, height, 1);
  if (bytes <= 0 || static_cast<size_t>(bytes) > size)
    return -EINVAL;
  int ret = av_image_fill_arrays(frame->data, frame->linesize,
                                 static_cast<uint8_t *>(input->GetPtr()),
                                 Context_->pix_fmt, width, height, 1);
  if (ret < 0)
    return ret;
  frame->pts = next_pts;
  input->BeginCPUAccess(true);
  ret = avcodec_send_frame(Context_, frame);
  input->EndCPUAccess(true);
  if (ret == 0) {
    timestamps.emplace(next_pts++, input->GetUSTimeStamp());
    flush_requested = input->IsEOF();
  }
  return ret;
}

std::shared_ptr<MediaBuffer> FFMpegVideoEncoder::FetchOutput() {
  std::lock_guard<std::mutex> guard(codec_mutex);
  if (!Context_ || finished) {
    errno = finished ? 0 : EINVAL;
    return nullptr;
  }
  auto packet = std::shared_ptr<AVPacket>(av_packet_alloc(), [](AVPacket *pkt) {
    av_packet_free(&pkt);
  });
  if (!packet) {
    errno = ENOMEM;
    return nullptr;
  }
  int ret = avcodec_receive_packet(Context_, packet.get());
  if (ret == AVERROR(EAGAIN) && flush_requested && !draining) {
    // Defer the flush until all immediately available packets have been
    // removed. This also handles a final nonempty input carrying EOF.
    ret = avcodec_send_frame(Context_, nullptr);
    if (!ret) {
      draining = true;
      ret = avcodec_receive_packet(Context_, packet.get());
    }
  }
  if (ret == AVERROR_EOF) {
    finished = true;
    if (!timestamps.empty()) {
      errno = EIO;
      return nullptr;
    }
    auto eos = std::make_shared<MediaBuffer>();
    eos->SetType(GetConfig().type);
    eos->SetEOF(true);
    return eos;
  }
  if (ret < 0) {
    errno = ret == AVERROR(EAGAIN) ? EAGAIN : EIO;
    return nullptr;
  }
  const auto stamp = timestamps.find(packet->pts);
  if (stamp == timestamps.end() || !packet->data || packet->size <= 0) {
    errno = EIO;
    return nullptr;
  }
  auto buffer = std::make_shared<MediaBuffer>(packet->data, packet->size);
  buffer->SetUserData(packet);
  buffer->SetValidSize(packet->size);
  buffer->SetType(GetConfig().type);
  buffer->SetUSTimeStamp(stamp->second);
  timestamps.erase(stamp);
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
const char *FACTORY(FFMpegVideoEncoder)::OutPutDataType() {
  return TYPENEAR(VIDEO_H264) TYPENEAR(VIDEO_H265) TYPENEAR(VIDEO_MJPEG)
      IMAGE_JPEG;
}

} // namespace easymedia
