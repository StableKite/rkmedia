// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "demuxer.h"

#include "buffer.h"
#include "media_type.h"

#include <cerrno>
#include <climits>

#pragma GCC diagnostic push
#pragma GCC diagnostic warning "-Wunused-variable"
extern "C" {
#include <vorbis/vorbisfile.h>
}
#pragma GCC diagnostic pop

namespace easymedia {

// libvorbisfile has already provided a convenient demux and decode functions
// without call the interfaces of libvorbis and libogg
class OggVorbisDemuxer : public Demuxer {
public:
  OggVorbisDemuxer(const char *param);
  virtual ~OggVorbisDemuxer();
  static const char *GetDemuxName() { return "oggvorbis"; }
  virtual bool IncludeDecoder() final { return true; }
  virtual bool Init(std::shared_ptr<Stream> input,
                    MediaConfig *out_cfg) override;
  virtual char **GetComment() override;
  virtual std::shared_ptr<MediaBuffer> Read(size_t request_size = 0) override;

private:
  static size_t ReadInput(void *ptr, size_t size, size_t count, void *ctx);
  static int SeekInput(void *ctx, ogg_int64_t pos, int whence);
  static long TellInput(void *ctx);
  OggVorbis_File vf = {};
  std::shared_ptr<Stream> source;
  bool opened = false;
  bool read_error = false;
};

OggVorbisDemuxer::OggVorbisDemuxer(const char *param) : Demuxer(param) {}

OggVorbisDemuxer::~OggVorbisDemuxer() {
  if (opened)
    ov_clear(&vf);
}

size_t OggVorbisDemuxer::ReadInput(void *ptr, size_t size, size_t count,
                                    void *ctx) {
  auto self = static_cast<OggVorbisDemuxer *>(ctx);
  if (self->read_error)
    return 0;
  errno = 0;
  size_t n = self->source->Read(ptr, size, count);
  // Stream::Read can return SIZE_MAX on error. vorbisfile expects fread.
  if (n > count || (!n && errno && !self->source->Eof())) {
    self->read_error = true;
    return 0;
  }
  return n;
}

int OggVorbisDemuxer::SeekInput(void *ctx, ogg_int64_t pos, int whence) {
  return static_cast<OggVorbisDemuxer *>(ctx)->source->Seek(pos, whence);
}

long OggVorbisDemuxer::TellInput(void *ctx) {
  return static_cast<OggVorbisDemuxer *>(ctx)->source->Tell();
}

bool OggVorbisDemuxer::Init(std::shared_ptr<Stream> input,
                            MediaConfig *out_cfg) {
  if (opened || !out_cfg)
    return false;
  read_error = false;
  vf = {};
  int ret = 0;

  if (!input) {
    // Let libvorbisfile open and close a standard file.
    if (path.empty()) {
      RKMEDIA_LOGI("you need pass path=xxx when construct OggVorbisDemuxer\n");
      return false;
    }
    ret = ov_fopen(path.c_str(), &vf);
  } else {
    // Keep callbacks alive through ov_clear. Do not close a caller-owned stream.
    source = std::move(input);
    ov_callbacks callbacks = {};
    callbacks.read_func = ReadInput;
    if (source->Seekable()) {
      callbacks.seek_func = SeekInput;
      callbacks.tell_func = TellInput;
    }
    ret = ov_open_callbacks(this, &vf, nullptr, 0, callbacks);
  }
  if (ret) {
    RKMEDIA_LOGI(
        "input invalid, access trouble or not an Ogg bitstream: ret=%d\n", ret);
    source.reset();
    return false;
  }

  vorbis_info *vi = ov_info(&vf, -1);
  if (read_error || !vi || vi->channels <= 0 || vi->rate <= 0 ||
      vi->rate > INT_MAX) {
    ov_clear(&vf);
    source.reset();
    return false;
  }
  opened = true;
  *out_cfg = {};
  AudioConfig &aud_cfg = out_cfg->aud_cfg;
  SampleInfo &sample_info = aud_cfg.sample_info;
  sample_info.fmt = SAMPLE_FMT_S16; // rockchip's audio codec totally only S16LE
  sample_info.channels = vi->channels;
  sample_info.sample_rate = vi->rate;
  sample_info.nb_samples = 0;
  long bitrate = ov_bitrate(&vf, -1);
  aud_cfg.bit_rate = bitrate > 0 && bitrate <= INT_MAX ? bitrate : 0;
  aud_cfg.codec_type = CODEC_TYPE_VORBIS;
  out_cfg->type = Type::Audio;

  total_time = ov_time_total(&vf, -1);
  if (total_time < 0)
    total_time = 0.0f; // unknown time length

  return true;
}

char **OggVorbisDemuxer::GetComment() {
  if (!opened)
    return nullptr;
  vorbis_comment *vc = ov_comment(&vf, -1);
  return vc ? vc->user_comments : NULL;
}

std::shared_ptr<MediaBuffer> OggVorbisDemuxer::Read(size_t request_size) {
  static const size_t buffer_len = 2048 * 4;
  if (request_size == 0)
    request_size = buffer_len;
  auto current = opened ? ov_info(&vf, -1) : nullptr;
  if (!current || request_size > INT_MAX ||
      request_size < static_cast<size_t>(current->channels) * 2) {
    errno = EINVAL;
    return nullptr;
  }
  auto sb = std::make_shared<SampleBuffer>(MediaBuffer::Alloc2(request_size));
  if (!sb->GetPtr())
    return nullptr;
  int current_section = -1;
  long ret = ov_read(&vf, static_cast<char *>(sb->GetPtr()), request_size,
                     0, 2, 1, &current_section);
  if (read_error || ret < 0) {
    errno = EIO;
    return nullptr;
  }
  if (ret > 0) {
    vorbis_info *vi = ov_info(&vf, -1);
    if (!vi || vi->channels <= 0 || vi->rate <= 0 || vi->rate > INT_MAX ||
        ret % (vi->channels * 2))
      return nullptr;
    SampleInfo &info = sb->GetSampleInfo();
    info.fmt = SAMPLE_FMT_S16;
    info.channels = vi->channels;
    info.sample_rate = vi->rate;
    info.nb_samples = ret / (vi->channels * 2);
  } else {
    sb->SetEOF(true);
  }
  sb->SetValidSize(ret);

  return sb;
}

DEFINE_DEMUXER_FACTORY(OggVorbisDemuxer, Demuxer)
const char *FACTORY(OggVorbisDemuxer)::ExpectedInputDataType() {
  return STREAM_OGG;
}
const char *FACTORY(OggVorbisDemuxer)::OutPutDataType() {
  return AUDIO_PCM_S16;
}

} // namespace easymedia
