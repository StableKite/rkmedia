// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "muxer.h"

#include <cerrno>
#include <climits>
#include <cstring>

#include "buffer.h"
#include "ffmpeg_utils.h"

namespace easymedia {

class FFMPEGMuxer : public Muxer {
public:
  explicit FFMPEGMuxer(const char *param);
  ~FFMPEGMuxer() override;
  static const char *GetMuxName() { return "ffmpeg"; }

  bool Init() override;
  bool NewMuxerStream(const MediaConfig &mc,
                      const std::shared_ptr<MediaBuffer> &extra,
                      int &stream_no) override;
  bool SetIoStream(std::shared_ptr<Stream>) override { return false; }
  bool SetWriteCallback(void *handler, write_callback_func cb) override {
    return state == State::Setup && Muxer::SetWriteCallback(handler, cb);
  }
  std::shared_ptr<MediaBuffer> WriteHeader(int stream_no) override;
  std::shared_ptr<MediaBuffer> Write(std::shared_ptr<MediaBuffer> data,
                                     int stream_no) override;

private:
#if LIBAVFORMAT_VERSION_MAJOR >= 61
  static int WritePacket(void *opaque, const uint8_t *buf, int size);
#else
  static int WritePacket(void *opaque, uint8_t *buf, int size);
#endif
  bool ValidStream(int id) const {
    return context && id >= 0 &&
           static_cast<unsigned>(id) < context->nb_streams;
  }
  bool CheckWrite(int ret, const char *operation);
  bool WriteFrame(const MediaBuffer &data, int id);

  enum class State { Setup, Writing, Closed, Failed };
  State state = State::Setup;
  std::string path;
  std::string oformat;
  AVFormatContext *context = nullptr;
  AVDictionary *options = nullptr;
  AVPacket *packet = nullptr;
  std::shared_ptr<MediaBuffer> empty = std::make_shared<MediaBuffer>();
  int64_t origin = AV_NOPTS_VALUE;
  std::vector<int64_t> last_pts;
};

#if LIBAVFORMAT_VERSION_MAJOR >= 61
int FFMPEGMuxer::WritePacket(void *opaque, const uint8_t *buf, int size) {
#else
int FFMPEGMuxer::WritePacket(void *opaque, uint8_t *buf, int size) {
#endif
  auto *self = static_cast<FFMPEGMuxer *>(opaque);
  if (!self || !self->m_write_callback_func || !buf || size < 0)
    return AVERROR(EINVAL);
  int written = self->m_write_callback_func(self->m_handler,
                                            const_cast<uint8_t *>(buf), size);
  return written == size || written < 0 ? written : AVERROR(EIO);
}

FFMPEGMuxer::FFMPEGMuxer(const char *param) : Muxer(param) {
  std::map<std::string, std::string> params;
  std::string dictionary;
  std::list<std::pair<const std::string, std::string &>> keys = {
      {KEY_PATH, path},
      {KEY_OUTPUTDATATYPE, oformat},
      {KEY_MUXER_FFMPEG_AVDICTIONARY, dictionary}};
  parse_media_param_match(param, params, keys);

  std::list<std::string> entries;
  parse_media_param_list(dictionary.c_str(), entries, ',');
  for (const auto &entry : entries) {
    auto sep = entry.find('-');
    if (!sep || sep == std::string::npos || sep + 1 == entry.size()) {
      RKMEDIA_LOGI("Invalid FFmpeg option: %s\n", entry.c_str());
      continue;
    }
    if (av_dict_set(&options, entry.substr(0, sep).c_str(),
                    entry.c_str() + sep + 1, 0) < 0)
      state = State::Failed;
  }
}

FFMPEGMuxer::~FFMPEGMuxer() {
  av_dict_free(&options);
  av_packet_free(&packet);
  if (!context)
    return;
  if (context->pb && (context->flags & AVFMT_FLAG_CUSTOM_IO)) {
    av_freep(&context->pb->buffer);
    avio_context_free(&context->pb);
  } else if (context->pb && !(context->oformat->flags & AVFMT_NOFILE)) {
    avio_closep(&context->pb);
  }
  avformat_free_context(context);
}

bool FFMPEGMuxer::Init() {
  if (state != State::Setup || context || (path.empty() && oformat.empty()))
    return false;
  int ret = avformat_alloc_output_context2(
      &context, nullptr, oformat.empty() ? nullptr : oformat.c_str(),
      path.c_str());
  if (ret < 0 || !context) {
    PrintAVError(ret, "Cannot create output", path.c_str());
    return false;
  }
  packet = av_packet_alloc();
  return packet != nullptr;
}

static bool ConfigureStream(const MediaConfig &mc, AVCodecParameters *par,
                            AVRational &time_base) {
  switch (mc.type) {
  case Type::Image:
  case Type::Video: {
    const bool raw = mc.type == Type::Image;
    const auto &ic = raw ? mc.img_cfg : mc.vid_cfg.image_cfg;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id =
        raw ? AV_CODEC_ID_RAWVIDEO : CodecTypeToAVCodecID(ic.codec_type);
    auto fmt = PixFmtToAVPixFmt(ic.image_info.pix_fmt);
    par->format = fmt;
    par->width = ic.image_info.width;
    par->height = ic.image_info.height;
    if (par->width <= 0 || par->height <= 0 ||
        avcodec_get_type(par->codec_id) != par->codec_type)
      return false;
    if (raw) {
      if (fmt == AV_PIX_FMT_NONE)
        return false;
      par->codec_tag = avcodec_pix_fmt_to_codec_tag(fmt);
    } else {
      const auto &vc = mc.vid_cfg;
      if (vc.frame_rate <= 0 || vc.frame_rate_den < 0)
        return false;
      time_base = {vc.frame_rate_den ? vc.frame_rate_den : 1, vc.frame_rate};
      par->bit_rate = vc.bit_rate;
      par->profile = vc.profile;
      par->level = vc.level;
    }
    return true;
  }
  case Type::Audio: {
    const auto &ac = mc.aud_cfg;
    par->codec_type = AVMEDIA_TYPE_AUDIO;
    par->codec_id = CodecTypeToAVCodecID(ac.codec_type);
    par->sample_rate = ac.sample_info.sample_rate;
    if (avcodec_get_type(par->codec_id) != par->codec_type ||
        par->sample_rate <= 0 || ac.sample_info.nb_samples < 0 ||
        !FFmpegSetCodecParametersChannels(par, ac.sample_info.channels))
      return false;
    par->format = SampleFmtToAVSamFmt(ac.sample_info.fmt);
    par->bit_rate = ac.bit_rate;
    if (par->codec_id == AV_CODEC_ID_MP2 || par->codec_id == AV_CODEC_ID_AAC)
      par->frame_size = ac.sample_info.nb_samples;
    time_base = {1, par->sample_rate};
    return true;
  }
  default:
    return false;
  }
}

static bool CopyExtra(AVCodecParameters *par, const void *data, size_t size) {
  if (!data || size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
    return false;
  par->extradata =
      static_cast<uint8_t *>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
  if (!par->extradata)
    return false;
  memcpy(par->extradata, data, size);
  par->extradata_size = static_cast<int>(size);
  return true;
}

static bool ConfigureExtra(AVCodecParameters *par,
                           const std::shared_ptr<MediaBuffer> &extra) {
  if (extra && extra->GetValidSize())
    return extra->GetValidSize() <= extra->GetSize() &&
           CopyExtra(par, extra->GetPtr(), extra->GetValidSize());
  if (par->codec_id != AV_CODEC_ID_AAC)
    return true;

  // AudioSpecificConfig for AAC-LC. Other layouts need an explicit config.
  static constexpr int rates[] = {96000, 88200, 64000, 48000, 44100,
                                  32000, 24000, 22050, 16000, 12000,
                                  11025, 8000,  7350};
  int channels = FFmpegCodecParametersChannels(par);
  if (channels == 8)
    channels = 7; // channel configuration 7 denotes 7.1
  else if (channels < 1 || channels > 6)
    return false;
  int index = 0;
  for (int rate : rates) {
    if (rate == par->sample_rate) {
      // Object type 2, sample rate index, channel configuration, three
      // zero GASpecificConfig bits, then sync extension 0x2b7 (SBR absent).
      const uint8_t config[] = {
          static_cast<uint8_t>(0x10 | (index >> 1)),
          static_cast<uint8_t>(((index & 1) << 7) | (channels << 3)), 0x56,
          0xe5, 0};
      return CopyExtra(par, config, sizeof(config));
    }
    ++index;
  }
  return false;
}

bool FFMPEGMuxer::NewMuxerStream(const MediaConfig &mc,
                                 const std::shared_ptr<MediaBuffer> &extra,
                                 int &stream_no) {
  stream_no = -1;
  if (!context || state != State::Setup)
    return false;
  AVRational time_base{1, 1};
  AVCodecParameters *par = avcodec_parameters_alloc();
  if (!par)
    return false;
  // Validate before avformat_new_stream, which cannot be rolled back.
  if (!ConfigureStream(mc, par, time_base) || !ConfigureExtra(par, extra)) {
    avcodec_parameters_free(&par);
    return false;
  }
  AVStream *stream = avformat_new_stream(context, nullptr);
  if (!stream) {
    avcodec_parameters_free(&par);
    return false;
  }
  // Both objects were allocated by avcodec_parameters_alloc. Transfer the
  // populated one, including the padded extradata, to the format context.
  std::swap(stream->codecpar, par);
  avcodec_parameters_free(&par);
  stream_no = stream->id = stream->index;
  stream->time_base = time_base;
  if (mc.type == Type::Video)
    stream->avg_frame_rate = av_inv_q(time_base);
  last_pts.push_back(AV_NOPTS_VALUE);
  return true;
}

bool FFMPEGMuxer::CheckWrite(int ret, const char *operation) {
  if (ret >= 0 && context->pb)
    ret = context->pb->error;
  if (ret >= 0)
    return true;
  PrintAVError(ret, operation, path.c_str());
  state = State::Failed;
  return false;
}

std::shared_ptr<MediaBuffer> FFMPEGMuxer::WriteHeader(int stream_no) {
  if (!ValidStream(stream_no))
    return nullptr;
  if (state == State::Writing)
    return empty;
  if (state != State::Setup)
    return nullptr;

  state = State::Failed;
  if (m_write_callback_func) {
    const int size = oformat == MUXER_MPEG_TS ? 188 * 1000 : 102400;
    auto buffer = static_cast<uint8_t *>(av_malloc(size));
    if (!buffer)
      return nullptr;
    context->pb = avio_alloc_context(buffer, size, 1, this, nullptr,
                                     &FFMPEGMuxer::WritePacket, nullptr);
    if (!context->pb) {
      av_free(buffer);
      return nullptr;
    }
    context->flags |= AVFMT_FLAG_CUSTOM_IO;
  } else if (!(context->oformat->flags & AVFMT_NOFILE)) {
    if (!CheckWrite(avio_open(&context->pb, path.c_str(), AVIO_FLAG_WRITE),
                    "Cannot open output"))
      return nullptr;
  }
  if (!CheckWrite(avformat_write_header(context, &options),
                  "Cannot write header"))
    return nullptr;
  state = State::Writing;
  return empty;
}

bool FFMPEGMuxer::WriteFrame(const MediaBuffer &data, int id) {
  const size_t size = data.GetValidSize();
  const int64_t ts = data.GetUSTimeStamp();
  if (!data.GetPtr() || size > data.GetSize() || size > INT_MAX ||
      ts == AV_NOPTS_VALUE)
    return false;
  if (origin == AV_NOPTS_VALUE)
    origin = ts;
  if ((origin < 0 && ts > INT64_MAX + origin) ||
      (origin > 0 && ts <= INT64_MIN + origin))
    return false;

  auto stream = context->streams[id];
  auto tb = stream->time_base;
  auto pts = av_rescale_q(ts - origin, AVRational{1, 1000000}, tb);
  if (pts == AV_NOPTS_VALUE || last_pts[id] == INT64_MAX)
    return false;
  if (pts <= last_pts[id])
    pts = last_pts[id] + 1;

  packet->data = static_cast<uint8_t *>(data.GetPtr());
  packet->size = static_cast<int>(size);
  packet->stream_index = id;
  packet->dts = packet->pts = pts;
  if (data.GetUserFlag() & MediaBuffer::kIntra)
    packet->flags |= AV_PKT_FLAG_KEY;
  if (stream->avg_frame_rate.num > 0)
    packet->duration = av_rescale_q(1, av_inv_q(stream->avg_frame_rate), tb);
  else if (stream->codecpar->frame_size > 0 &&
           stream->codecpar->sample_rate > 0)
    packet->duration =
        av_rescale_q(stream->codecpar->frame_size,
                     AVRational{1, stream->codecpar->sample_rate}, tb);

  int ret = av_write_frame(context, packet);
  av_packet_unref(packet);
  if (!CheckWrite(ret, "Cannot write packet"))
    return false;
  last_pts[id] = pts;
  return true;
}

std::shared_ptr<MediaBuffer>
FFMPEGMuxer::Write(std::shared_ptr<MediaBuffer> data, int stream_no) {
  if (state != State::Writing || !ValidStream(stream_no))
    return nullptr;
  if (data && data->GetValidSize() && !WriteFrame(*data, stream_no))
    return nullptr;
  if (!data || data->IsEOF()) {
    state = State::Closed;
    int ret = av_write_trailer(context);
    if (context->pb)
      avio_flush(context->pb);
    if (!CheckWrite(ret, "Cannot finalize output"))
      return nullptr;
    if (context->pb && !(context->flags & AVFMT_FLAG_CUSTOM_IO) &&
        !(context->oformat->flags & AVFMT_NOFILE) &&
        !CheckWrite(avio_closep(&context->pb), "Cannot close output"))
      return nullptr;
  }
  return empty;
}

DEFINE_COMMON_MUXER_FACTORY(FFMPEGMuxer)
const char *FACTORY(FFMPEGMuxer)::ExpectedInputDataType() {
  return TYPE_ANYTHING;
}
const char *FACTORY(FFMPEGMuxer)::OutPutDataType() { return TYPE_NOTHING; }

} // namespace easymedia
