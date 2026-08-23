// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <assert.h>

#include "buffer.h"
#include "encoder.h"
#include "ffmpeg_utils.h"
#include "media_type.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_AENC

namespace easymedia {

// A encoder which call the ffmpeg interface.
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
  enum AVSampleFormat input_fmt;
  std::string output_data_type;
  std::string ff_codec_name;
};

FFMPEGAudioEncoder::FFMPEGAudioEncoder(const char *param)
    : av_codec(nullptr), avctx(nullptr), input_fmt(AV_SAMPLE_FMT_NONE) {
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_OUTPUTDATATYPE, output_data_type));
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_NAME, ff_codec_name));
  parse_media_param_match(param, params, req_list);
}

FFMPEGAudioEncoder::~FFMPEGAudioEncoder() {
  if (frame) {
    av_frame_free(&frame);
  }
  if (avctx) {
    avcodec_free_context(&avctx);
  }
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
  if (!av_codec) {
    RKMEDIA_LOGI(
        "Fail to find ffmpeg codec, request codec name=%s, or format=%s\n",
        ff_codec_name.c_str(), output_data_type.c_str());
    return false;
  }
  avctx = avcodec_alloc_context3(av_codec);
  if (!avctx) {
    RKMEDIA_LOGI("Fail to avcodec_alloc_context3\n");
    return false;
  }
  RKMEDIA_LOGI("av codec name=%s\n",
               av_codec->long_name ? av_codec->long_name : av_codec->name);
  return true;
}

bool FFMPEGAudioEncoder::InitConfig(const MediaConfig &cfg) {
  const AudioConfig &ac = cfg.aud_cfg;
  input_fmt = avctx->sample_fmt = SampleFmtToAVSamFmt(ac.sample_info.fmt);
  avctx->bit_rate = ac.bit_rate;
  avctx->sample_rate = ac.sample_info.sample_rate;
  if (!FFmpegSetCodecChannels(avctx, ac.sample_info.channels)) {
    RKMEDIA_LOGI("invalid audio channel count: %d\n", ac.sample_info.channels);
    return false;
  }
  // avctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  int av_ret = avcodec_open2(avctx, av_codec, NULL);
  if (av_ret < 0) {
    PrintAVError(av_ret, "Fail to avcodec_open2", av_codec->long_name);
    return false;
  }
  auto mc = cfg;
  mc.type = Type::Audio;
  mc.aud_cfg.codec_type = codec_type;
  if (!(avctx->codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE))
    mc.aud_cfg.sample_info.nb_samples = avctx->frame_size;

  frame = av_frame_alloc();
  if (!frame) {
    fprintf(stderr, "Could not allocate audio frame\n");
    return false;
  }
  auto &info = mc.aud_cfg.sample_info;
  frame->nb_samples = info.nb_samples;
  if (!FFmpegSetFrameChannels(frame, info.channels)) {
    RKMEDIA_LOGI("invalid audio frame channel count: %d\n", info.channels);
    return false;
  }
  frame->format = input_fmt;

  return AudioEncoder::InitConfig(mc);
}

int FFMPEGAudioEncoder::GetNbSamples() { return avctx ? avctx->frame_size : 0; }

int FFMPEGAudioEncoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  int ret = 0;
  if (input && input->IsValid()) {
    if ((input->GetType() != Type::Audio)) {
      RKMEDIA_LOGE("AENC: input buffer not Audio type.\n");
      return 0;
    }
    auto in = std::static_pointer_cast<SampleBuffer>(input);
    if ((av_codec->id == AV_CODEC_ID_AAC) &&
        (in->GetSampleFormat() != SAMPLE_FMT_FLTP)) {
      SampleInfo sampleinfo = {};
      sampleinfo.fmt = SAMPLE_FMT_FLTP;
      sampleinfo.channels = FFmpegCodecChannels(avctx);
      sampleinfo.nb_samples = avctx->frame_size;
      // from S16 to FLT
      int buffer_size = FFmpegCodecChannels(avctx) *
                        av_get_bytes_per_sample(avctx->sample_fmt) *
                        avctx->frame_size;
      auto buffer = std::make_shared<easymedia::SampleBuffer>(
          MediaBuffer::Alloc2(buffer_size), sampleinfo);
      uint8_t *po = (uint8_t *)buffer->GetPtr();
      uint8_t *pi = (uint8_t *)in->GetPtr();
      int is = av_get_bytes_per_sample(AV_SAMPLE_FMT_S16);
      int os = av_get_bytes_per_sample(avctx->sample_fmt);

      conv_AV_SAMPLE_FMT_S16_to_AV_SAMPLE_FMT_FLT(po, pi, is, os,
                                                  po + buffer_size);

      if (FFmpegCodecChannels(avctx) > 1) {
        // from FLT to FLTP
        auto fltp_buf = std::make_shared<easymedia::SampleBuffer>(
            MediaBuffer::Alloc2(buffer_size), sampleinfo);
        conv_package_to_planar((uint8_t *)fltp_buf->GetPtr(),
                               (uint8_t *)buffer->GetPtr(), sampleinfo);
        buffer = fltp_buf;
      }
      buffer->SetSamples(avctx->frame_size);
      buffer->SetUSTimeStamp(in->GetUSTimeStamp());
      buffer->SetValidSize(buffer_size);
      in = buffer;
    }
    if (in->GetSamples() > 0) {
      frame->nb_samples =
          in->GetValidSize() /
          (FFmpegCodecChannels(avctx) * av_get_bytes_per_sample(avctx->sample_fmt));
      ret = avcodec_fill_audio_frame(frame, FFmpegCodecChannels(avctx), avctx->sample_fmt,
                                     (const uint8_t *)in->GetPtr(),
                                     in->GetValidSize(), 0);
      if (ret < 0) {
        PrintAVError(ret, "Fail to fill audio frame\n", av_codec->long_name);
        return -1;
      }
      frame->pts = in->GetUSTimeStamp();
    }
    ret = avcodec_send_frame(avctx, frame);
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
  auto pkt = av_packet_alloc();
  if (!pkt)
    return nullptr;
  std::shared_ptr<MediaBuffer> buffer = std::make_shared<MediaBuffer>(
      pkt->data, 0, -1, pkt, __ffmpeg_packet_free);

  int ret = avcodec_receive_packet(avctx, pkt);
  if (ret < 0) {
    if (ret == AVERROR(EAGAIN)) {
      errno = EAGAIN;
      return nullptr;
    } else if (ret == AVERROR_EOF) {
      buffer->SetEOF(true);
      return buffer;
    }
    errno = EFAULT;
    PrintAVError(ret, "Fail to receiver from encoder", av_codec->long_name);
    return nullptr;
  }
  buffer->SetPtr(pkt->data);
  buffer->SetValidSize(pkt->size);
  buffer->SetUSTimeStamp(pkt->pts);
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
