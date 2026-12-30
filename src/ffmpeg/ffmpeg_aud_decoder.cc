// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cerrno>
#include <climits>
#include <cmath>
#include <cstring>
#include <vector>

#include "buffer.h"
#include "decoder.h"
#include "ffmpeg_utils.h"
#include "media_type.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_ADEC

namespace easymedia {

class FFMPEGAudioDecoder : public AudioDecoder {
public:
  FFMPEGAudioDecoder(const char *param);
  virtual ~FFMPEGAudioDecoder();
  static const char *GetCodecName() { return "ffmpeg_aud"; }
  virtual bool Init() override;
  virtual bool InitConfig(const MediaConfig &cfg) override;
  virtual int Process(const std::shared_ptr<MediaBuffer> &,
                      std::shared_ptr<MediaBuffer> &,
                      std::shared_ptr<MediaBuffer>) override {
    errno = ENOSYS;
    return -1;
  }
  virtual int SendInput(const std::shared_ptr<MediaBuffer> &input) override;
  virtual std::shared_ptr<MediaBuffer> FetchOutput() override;

private:
  const AVCodec *av_codec;
  AVCodecContext *avctx;
  AVCodecParserContext *parser;
  AVPacket *avpkt;
  std::string input_data_type;
  std::string ff_codec_name;
  bool need_parser;
  std::vector<uint8_t> padded;
  const void *pending_input = nullptr;
  size_t pending_bytes = 0;
  size_t consumed = 0;
  int64_t fragment_pts = AV_NOPTS_VALUE;
};

FFMPEGAudioDecoder::FFMPEGAudioDecoder(const char *param)
    : av_codec(nullptr), avctx(nullptr), parser(nullptr), avpkt(nullptr),
      need_parser(true) {
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_INPUTDATATYPE, input_data_type));
  req_list.push_back(
      std::pair<const std::string, std::string &>(KEY_NAME, ff_codec_name));
  parse_media_param_match(param, params, req_list);
}

FFMPEGAudioDecoder::~FFMPEGAudioDecoder() {
  if (avpkt) {
    av_packet_free(&avpkt);
  }
  if (avctx) {
    avcodec_free_context(&avctx);
  }
  if (parser) {
    av_parser_close(parser);
  }
}

bool FFMPEGAudioDecoder::Init() {
  if (input_data_type.empty()) {
    RKMEDIA_LOGI("missing %s\n", KEY_INPUTDATATYPE);
    return false;
  }
  codec_type = StringToCodecType(input_data_type.c_str());
  if (codec_type == CODEC_TYPE_G711A || codec_type == CODEC_TYPE_G711U)
    need_parser = false;
  if (!ff_codec_name.empty()) {
    av_codec = avcodec_find_decoder_by_name(ff_codec_name.c_str());
  } else {
    AVCodecID id = CodecTypeToAVCodecID(codec_type);
    av_codec = avcodec_find_decoder(id);
  }
  if (!av_codec || av_codec->type != AVMEDIA_TYPE_AUDIO) {
    RKMEDIA_LOGI(
        "Fail to find ffmpeg codec, request codec name=%s, or format=%s\n",
        ff_codec_name.c_str(), input_data_type.c_str());
    return false;
  }

  return true;
}

bool FFMPEGAudioDecoder::InitConfig(const MediaConfig &cfg) {
  if (!av_codec)
    return false;
  const auto &info = cfg.aud_cfg.sample_info;
  auto ctx = avcodec_alloc_context3(av_codec);
  if (!ctx)
    return false;
  ctx->pkt_timebase = {1, 1000000};
  if (!need_parser) {
    if (info.sample_rate <= 0 || info.channels > NUM_DATA_POINTERS ||
        !FFmpegSetCodecChannels(ctx, info.channels)) {
      avcodec_free_context(&ctx);
      return false;
    }
    ctx->sample_rate = info.sample_rate;
  }
  auto next_parser = need_parser ? av_parser_init(av_codec->id) : nullptr;
  auto pkt = av_packet_alloc();
  if ((need_parser && !next_parser) || !pkt ||
      avcodec_open2(ctx, av_codec, nullptr) < 0 ||
      FFmpegCodecChannels(ctx) > NUM_DATA_POINTERS) {
    if (next_parser)
      av_parser_close(next_parser);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    return false;
  }

  if (parser)
    av_parser_close(parser);
  av_packet_free(&avpkt);
  avcodec_free_context(&avctx);
  avpkt = pkt;
  avctx = ctx;
  parser = next_parser;
  pending_input = nullptr;
  pending_bytes = consumed = 0;
  fragment_pts = AV_NOPTS_VALUE;
  auto mc = cfg;
  mc.type = Type::Audio;
  mc.aud_cfg.codec_type = codec_type;
  SetConfig(mc);
  return AudioDecoder::InitConfig(mc);
}

int FFMPEGAudioDecoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  if (!avctx || !avpkt)
    return -EINVAL;
  size_t size = input ? input->GetValidSize() : 0;
  auto data = size ? static_cast<uint8_t *>(input->GetPtr()) : nullptr;
  if (size &&
      (input->GetType() != Type::Audio || !data || size > input->GetSize() ||
       size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE))
    return -EINVAL;

  if (avpkt->size) {
    // The parser has advanced, but FFmpeg could not yet accept this packet.
    if (data != pending_input || size != pending_bytes)
      return -EAGAIN;
  } else {
    int64_t ts = size ? input->GetUSTimeStamp() : AV_NOPTS_VALUE;
    if (parser) {
      // av_parser_parse2 may look past the last byte. Exact-size and
      // non-padded caller buffers need a private, reusable tail of zeros.
      static constexpr uint8_t zeros[AV_INPUT_BUFFER_PADDING_SIZE] = {};
      auto bytes = data;
      if (size && (input->GetSize() - size < sizeof(zeros) ||
                   memcmp(data + size, zeros, sizeof(zeros)))) {
        padded.resize(size + sizeof(zeros));
        memcpy(padded.data(), data, size);
        memset(padded.data() + size, 0, sizeof(zeros));
        bytes = padded.data();
      }
      int ret = av_parser_parse2(parser, avctx, &avpkt->data, &avpkt->size,
                                 bytes, static_cast<int>(size), ts, ts, -1);
      if (ret < 0 || static_cast<size_t>(ret) > size ||
          (size && !ret && !avpkt->size)) {
        av_packet_unref(avpkt);
        return -EINVAL;
      }
      consumed = ret;
      // Some parsers assign the timestamp of the last fragment to the
      // assembled packet. A frame starts at its first byte.
      if (!avpkt->size) {
        if (consumed && fragment_pts == AV_NOPTS_VALUE)
          fragment_pts = ts;
      } else {
        if (fragment_pts != AV_NOPTS_VALUE)
          ts = fragment_pts;
        else if (parser->pts != AV_NOPTS_VALUE)
          ts = parser->pts;
        fragment_pts = AV_NOPTS_VALUE;
      }
    } else {
      avpkt->data = data;
      avpkt->size = static_cast<int>(size);
      consumed = size;
    }
    avpkt->pts = avpkt->dts = ts;
  }

  if (avpkt->size) {
    int ret = avcodec_send_packet(avctx, avpkt);
    if (ret == AVERROR(EAGAIN)) {
      if (av_packet_make_refcounted(avpkt) < 0) {
        av_packet_unref(avpkt);
        return -ENOMEM;
      }
      pending_input = data;
      pending_bytes = size;
      return -EAGAIN;
    }
    av_packet_unref(avpkt);
    pending_input = nullptr;
    pending_bytes = 0;
    if (ret < 0)
      return -EINVAL;
  }
  if (!size) {
    int ret = avcodec_send_packet(avctx, nullptr);
    return ret == AVERROR(EAGAIN) ? -EAGAIN : ret < 0 ? -EINVAL : 0;
  }
  // Support multiple packets per input. The capacity follows the pointer.
  if (consumed && consumed < size) {
    input->SetPtr(data + consumed);
    input->SetSize(input->GetSize() - consumed);
  }
  input->SetValidSize(size - consumed);
  return 0;
}

static int ReleaseFrame(void *arg) {
  auto frame = static_cast<AVFrame *>(arg);
  av_frame_free(&frame);
  return 0;
}

static SampleFormat SampleType(AVSampleFormat format) {
  for (auto fmt :
       {SAMPLE_FMT_U8, SAMPLE_FMT_S16, SAMPLE_FMT_S32, SAMPLE_FMT_FLT,
        SAMPLE_FMT_U8P, SAMPLE_FMT_S16P, SAMPLE_FMT_S32P, SAMPLE_FMT_FLTP})
    if (SampleFmtToAVSamFmt(fmt) == format)
      return fmt;
  return SAMPLE_FMT_NONE;
}

std::shared_ptr<MediaBuffer> FFMPEGAudioDecoder::FetchOutput() {
  if (!avctx) {
    errno = EINVAL;
    return nullptr;
  }
  auto frame = av_frame_alloc();
  if (!frame) {
    errno = ENOMEM;
    return nullptr;
  }
  int ret = avcodec_receive_frame(avctx, frame);
  if (ret < 0) {
    av_frame_free(&frame);
    if (ret == AVERROR_EOF) {
      auto eof = std::make_shared<MediaBuffer>();
      eof->SetEOF(true);
      return eof;
    }
    errno = ret == AVERROR(EAGAIN) ? EAGAIN : EFAULT;
    return nullptr;
  }
  auto fmt = static_cast<AVSampleFormat>(frame->format);
  int channels = FFmpegFrameChannels(frame);
  if (channels <= 0)
    channels = FFmpegCodecChannels(avctx);
  const int count = frame->nb_samples;
  const bool planar = av_sample_fmt_is_planar(fmt);
  const bool convert = av_codec->id == AV_CODEC_ID_AAC &&
                       (fmt == AV_SAMPLE_FMT_FLTP || fmt == AV_SAMPLE_FMT_FLT);
  const auto out_fmt = convert ? AV_SAMPLE_FMT_S16 : fmt;
  const int bytes =
      av_samples_get_buffer_size(nullptr, channels, count, out_fmt, 1);
  if (bytes <= 0 || channels <= 0 || channels > NUM_DATA_POINTERS) {
    av_frame_free(&frame);
    errno = EINVAL;
    return nullptr;
  }
  SampleInfo info = {SampleType(out_fmt), channels, frame->sample_rate, count};
  auto ts = frame->pts;
  std::shared_ptr<SampleBuffer> result;
  if (convert || (planar && channels > 1)) {
    // Separate planes are not necessarily adjacent in FFmpeg. The public
    // valid size describes a contiguous span as well as individual planes.
    auto storage = MediaBuffer::Alloc2(bytes);
    if (!storage.GetPtr()) {
      av_frame_free(&frame);
      errno = ENOMEM;
      return nullptr;
    }
    result = std::make_shared<SampleBuffer>(storage, info);
    if (convert) {
      auto dst = static_cast<int16_t *>(result->GetPtr());
      for (int ch = 0; ch < channels; ++ch) {
        auto src =
            reinterpret_cast<const float *>(frame->data[planar ? ch : 0]);
        for (int i = 0; i < count; ++i) {
          const int idx = i * channels + ch;
          dst[idx] = av_clip_int16(lrintf(src[planar ? i : idx] * 32768));
        }
      }
    } else {
      for (int ch = 0; ch < channels; ++ch) {
        auto dst =
            static_cast<uint8_t *>(result->GetPtr()) + ch * (bytes / channels);
        memcpy(dst, frame->data[ch], bytes / channels);
        result->SetPtrArray(dst, ch);
      }
    }
    av_frame_free(&frame);
  } else {
    MediaBuffer storage(frame->data[0], bytes, -1, frame, ReleaseFrame);
    result = std::make_shared<SampleBuffer>(storage, info);
  }
  result->SetPtrArray(result->GetPtr(), 0);
  result->SetValidSize(bytes);
  result->SetUSTimeStamp(ts);
  return result;
}

DEFINE_AUDIO_DECODER_FACTORY(FFMPEGAudioDecoder)
const char *FACTORY(FFMPEGAudioDecoder)::ExpectedInputDataType() {
  return AUDIO_PCM;
}
const char *FACTORY(FFMPEGAudioDecoder)::OutPutDataType() {
  return TYPE_ANYTHING;
}

} // namespace easymedia
