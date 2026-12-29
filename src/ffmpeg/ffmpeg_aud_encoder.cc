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
    : av_codec(nullptr), avctx(nullptr), frame(nullptr),
      input_fmt(AV_SAMPLE_FMT_NONE) {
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
  if (av_codec->id == AV_CODEC_ID_AAC && input_fmt == AV_SAMPLE_FMT_S16)
    input_fmt = avctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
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
  frame->sample_rate = avctx->sample_rate;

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
    if (!in->GetPtr() || in->GetSamples() <= 0 ||
        in->GetValidSize() > in->GetSize() || in->GetValidSize() > INT_MAX)
      return -EINVAL;
    if ((av_codec->id == AV_CODEC_ID_AAC) &&
        (in->GetSampleFormat() != SAMPLE_FMT_FLTP)) {
      const int channels = FFmpegCodecChannels(avctx);
      const int samples = in->GetSamples();
      if (in->GetSampleFormat() != SAMPLE_FMT_S16 || channels <= 0 ||
          channels != in->GetChannels() || samples > avctx->frame_size ||
          static_cast<size_t>(samples) * channels > in->GetValidSize() / sizeof(int16_t))
        return -EINVAL;

      // Convert interleaved S16 directly to planar float, including a short
      // final frame. No intermediate interleaved float allocation is needed.
      const int bytes = av_samples_get_buffer_size(
          nullptr, channels, samples, AV_SAMPLE_FMT_FLTP, 1);
      if (bytes <= 0)
        return -EINVAL;
      SampleInfo info = {SAMPLE_FMT_FLTP, channels, avctx->sample_rate, samples};
      auto converted = std::make_shared<SampleBuffer>(MediaBuffer::Alloc2(bytes), info);
      if (!converted->GetPtr())
        return -ENOMEM;
      const auto *pcm = static_cast<const int16_t *>(in->GetPtr());
      auto *planes = static_cast<float *>(converted->GetPtr());
      for (int ch = 0; ch < channels; ++ch)
        for (int i = 0; i < samples; ++i)
          planes[ch * samples + i] = pcm[i * channels + ch] * (1.0f / 32768);
      converted->SetSamples(samples);
      converted->SetUSTimeStamp(in->GetUSTimeStamp());
      in = converted;
    }
    if (in->GetSamples() > 0) {
      frame->nb_samples =
          in->GetValidSize() /
          (FFmpegCodecChannels(avctx) * av_get_bytes_per_sample(avctx->sample_fmt));
      ret = avcodec_fill_audio_frame(frame, FFmpegCodecChannels(avctx), avctx->sample_fmt,
                                     (const uint8_t *)in->GetPtr(),
                                     in->GetValidSize(), 1);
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
  buffer->SetSize(pkt->size);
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
