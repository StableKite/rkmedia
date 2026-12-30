// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cerrno>
#include <climits>
#include <cstring>

#include "buffer.h"
#include "encoder.h"
#include "ffmpeg_utils.h"
#include "media_type.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_AENC

namespace easymedia {

class FFMPEGAudioEncoder : public AudioEncoder {
public:
  FFMPEGAudioEncoder(const char *param);
  virtual ~FFMPEGAudioEncoder();
  static const char *GetCodecName() { return "ffmpeg_aud"; }
  virtual bool Init() override;
  virtual bool InitConfig(const MediaConfig &cfg) override;
  virtual int Process(const std::shared_ptr<MediaBuffer> &,
                      std::shared_ptr<MediaBuffer> &,
                      std::shared_ptr<MediaBuffer>) override {
    errno = ENOSYS;
    return -1;
  }
  virtual int GetNbSamples() override;
  // avcodec_send_frame()/avcodec_receive_packet()
  virtual int SendInput(const std::shared_ptr<MediaBuffer> &input) override;
  virtual std::shared_ptr<MediaBuffer> FetchOutput() override;

private:
  const AVCodec *av_codec;
  AVCodecContext *avctx;
  AVFrame *frame;
  AVFrame *converted = nullptr;
  int64_t origin = AV_NOPTS_VALUE;
  std::string output_data_type;
  std::string ff_codec_name;
};

FFMPEGAudioEncoder::FFMPEGAudioEncoder(const char *param)
    : av_codec(nullptr), avctx(nullptr), frame(nullptr) {
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_OUTPUTDATATYPE, output_data_type));
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_NAME, ff_codec_name));
  parse_media_param_match(param, params, req_list);
}

FFMPEGAudioEncoder::~FFMPEGAudioEncoder() {
  av_frame_free(&converted);
  av_frame_free(&frame);
  avcodec_free_context(&avctx);
}

bool FFMPEGAudioEncoder::Init() {
  if (output_data_type.empty()) {
    RKMEDIA_LOGI("missing %s\n", KEY_OUTPUTDATATYPE);
    return false;
  }
  codec_type = StringToCodecType(output_data_type.c_str());
  if (!ff_codec_name.empty()) {
    av_codec = avcodec_find_encoder_by_name(ff_codec_name.c_str());
  } else {
    AVCodecID id = CodecTypeToAVCodecID(codec_type);
    av_codec = avcodec_find_encoder(id);
  }
  if (!av_codec || av_codec->type != AVMEDIA_TYPE_AUDIO) {
    RKMEDIA_LOGI(
        "Fail to find ffmpeg codec, request codec name=%s, or format=%s\n",
        ff_codec_name.c_str(), output_data_type.c_str());
    return false;
  }
  RKMEDIA_LOGI("av codec name=%s\n",
               av_codec->long_name ? av_codec->long_name : av_codec->name);
  return true;
}

bool FFMPEGAudioEncoder::InitConfig(const MediaConfig &cfg) {
  const auto &ac = cfg.aud_cfg;
  const auto &info = ac.sample_info;
  const auto fmt = SampleFmtToAVSamFmt(info.fmt);
  if (!av_codec || info.channels <= 0 || info.channels > NUM_DATA_POINTERS ||
      info.sample_rate <= 0 || info.nb_samples < 0 || fmt == AV_SAMPLE_FMT_NONE)
    return false;

  // Prepare a new session first so a rejected reconfiguration leaves the
  // current stream usable.
  auto ctx = avcodec_alloc_context3(av_codec);
  if (!ctx)
    return false;
  const bool convert =
      av_codec->id == AV_CODEC_ID_AAC && fmt == AV_SAMPLE_FMT_S16;
  ctx->sample_fmt = convert ? AV_SAMPLE_FMT_FLTP : fmt;
  ctx->bit_rate = ac.bit_rate;
  ctx->sample_rate = info.sample_rate;
  // Encoders account for delay in samples. Convert deltas only, so the
  // first caller timestamp need not fall on an integral sample boundary.
  ctx->time_base = {1, av_codec->id == AV_CODEC_ID_AAC ? info.sample_rate
                                                       : 1000000};
  if (!FFmpegSetCodecChannels(ctx, info.channels) ||
      avcodec_open2(ctx, av_codec, nullptr) < 0) {
    avcodec_free_context(&ctx);
    return false;
  }
  auto mc = cfg;
  mc.type = Type::Audio;
  mc.aud_cfg.codec_type = codec_type;
  if (!(av_codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE))
    mc.aud_cfg.sample_info.nb_samples = ctx->frame_size;

  auto next = av_frame_alloc();
  if (!next || !FFmpegSetFrameChannels(next, info.channels)) {
    av_frame_free(&next);
    avcodec_free_context(&ctx);
    return false;
  }
  next->nb_samples = mc.aud_cfg.sample_info.nb_samples;
  next->format = ctx->sample_fmt;
  next->sample_rate = ctx->sample_rate;
  av_frame_free(&converted);
  av_frame_free(&frame);
  avcodec_free_context(&avctx);
  avctx = ctx;
  frame = next;
  origin = AV_NOPTS_VALUE;
  return AudioEncoder::InitConfig(mc);
}

int FFMPEGAudioEncoder::GetNbSamples() { return avctx ? avctx->frame_size : 0; }

int FFMPEGAudioEncoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  if (!avctx || !frame)
    return -EINVAL;
  int ret;
  if (input && input->IsValid()) {
    auto info = GetConfig().aud_cfg.sample_info;
    auto fmt = input->GetSampleFormat();
    // The Rockchip AAC flow requests FLTP, while ALSA sources may deliver
    // typed interleaved S16. Either representation can feed an FLTP encoder.
    if (av_codec->id == AV_CODEC_ID_AAC &&
        avctx->sample_fmt == AV_SAMPLE_FMT_FLTP &&
        (fmt == SAMPLE_FMT_S16 || fmt == SAMPLE_FMT_FLTP))
      info.fmt = fmt;
    size_t size = input->GetValidSize();
    const auto stride = GetSampleSize(info);
    if (input->GetType() != Type::Audio || !input->GetPtr() ||
        size > input->GetSize() || size > INT_MAX || !stride || size % stride)
      return -EINVAL;

    const int samples = static_cast<int>(size / stride);
    const int channels = FFmpegCodecChannels(avctx);
    if (avctx->frame_size > 0 && samples > avctx->frame_size)
      return -EINVAL;
    // C clients may deliver an untyped PCM buffer. Typed samples must agree
    // with the active configuration, including the actual number of frames.
    if (input->GetSampleFormat() != SAMPLE_FMT_NONE) {
      if (input->GetSampleFormat() != info.fmt)
        return -EINVAL;
      const auto &source = static_cast<SampleBuffer &>(*input).GetSampleInfo();
      if (source.channels != channels ||
          source.sample_rate != avctx->sample_rate ||
          source.nb_samples != samples)
        return -EINVAL;
    }

    AVFrame *out = frame;
    if (info.fmt == SAMPLE_FMT_S16 && avctx->sample_fmt == AV_SAMPLE_FMT_FLTP) {
      if (!converted) {
        converted = av_frame_alloc();
        if (!converted)
          return -ENOMEM;
        converted->nb_samples = avctx->frame_size;
        converted->format = avctx->sample_fmt;
        converted->sample_rate = avctx->sample_rate;
        if (!FFmpegSetFrameChannels(converted, channels) ||
            av_frame_get_buffer(converted, 0) < 0) {
          av_frame_free(&converted);
          return -ENOMEM;
        }
      }
      out = converted;
      // Keep the full allocation across short final frames. FFmpeg may still
      // hold a reference after a previous send, so check before writing.
      out->nb_samples = avctx->frame_size;
      if (av_frame_make_writable(out) < 0)
        return -ENOMEM;
      const auto *pcm = static_cast<const uint8_t *>(input->GetPtr());
      for (int ch = 0; ch < channels; ++ch) {
        auto dst = reinterpret_cast<float *>(out->data[ch]);
        for (int i = 0; i < samples; ++i) {
          int16_t value;
          memcpy(&value, pcm + (i * channels + ch) * sizeof(value),
                 sizeof(value));
          dst[i] = value * (1.0f / 32768);
        }
      }
      out->nb_samples = samples;
    } else {
      out->nb_samples = samples;
      ret = avcodec_fill_audio_frame(
          out, channels, avctx->sample_fmt,
          static_cast<const uint8_t *>(input->GetPtr()), static_cast<int>(size),
          1);
      if (ret < 0)
        return -EINVAL;
    }
    int64_t ts = input->GetUSTimeStamp();
    int64_t base = origin == AV_NOPTS_VALUE ? ts : origin;
    if (ts == AV_NOPTS_VALUE || (base < 0 && ts > INT64_MAX + base) ||
        (base > 0 && ts <= INT64_MIN + base))
      return -EINVAL;
    out->pts =
        av_rescale_q(ts - base, AVRational{1, 1000000}, avctx->time_base);
    if (out->pts == AV_NOPTS_VALUE)
      return -EINVAL;
    ret = avcodec_send_frame(avctx, out);
    if (ret >= 0)
      origin = base;
  } else {
    ret = avcodec_send_frame(avctx, nullptr);
  }
  if (ret < 0) {
    if (ret == AVERROR(EAGAIN))
      return -EAGAIN;
    PrintAVError(ret, "Fail to send frame to encoder", av_codec->long_name);
    return -1;
  }
  return 0;
}

static int __ffmpeg_packet_free(void *arg) {
  auto pkt = (AVPacket *)arg;
  av_packet_free(&pkt);
  return 0;
}

std::shared_ptr<MediaBuffer> FFMPEGAudioEncoder::FetchOutput() {
  if (!avctx) {
    errno = EINVAL;
    return nullptr;
  }
  auto pkt = av_packet_alloc();
  if (!pkt)
    return nullptr;
  int ret = avcodec_receive_packet(avctx, pkt);
  if (ret < 0) {
    av_packet_free(&pkt);
    if (ret == AVERROR(EAGAIN)) {
      errno = EAGAIN;
      return nullptr;
    } else if (ret == AVERROR_EOF) {
      auto buffer = std::make_shared<MediaBuffer>();
      buffer->SetEOF(true);
      return buffer;
    }
    errno = EFAULT;
    PrintAVError(ret, "Fail to receiver from encoder", av_codec->long_name);
    return nullptr;
  }
  auto buffer = std::make_shared<MediaBuffer>(pkt->data, pkt->size, -1, pkt,
                                              __ffmpeg_packet_free);
  buffer->SetValidSize(pkt->size);
  int64_t offset =
      av_rescale_q(pkt->pts, avctx->time_base, AVRational{1, 1000000});
  if (pkt->pts == AV_NOPTS_VALUE || origin == AV_NOPTS_VALUE ||
      offset == AV_NOPTS_VALUE || (offset > 0 && origin > INT64_MAX - offset) ||
      (offset < 0 && origin <= INT64_MIN - offset)) {
    errno = ERANGE;
    return nullptr;
  }
  buffer->SetUSTimeStamp(origin + offset);
  buffer->SetType(Type::Audio);
  return buffer;
}

DEFINE_AUDIO_ENCODER_FACTORY(FFMPEGAudioEncoder)
const char *FACTORY(FFMPEGAudioEncoder)::ExpectedInputDataType() {
  return AUDIO_PCM;
}
const char *FACTORY(FFMPEGAudioEncoder)::OutPutDataType() {
  return TYPE_ANYTHING;
}

} // namespace easymedia
