// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "encoder.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <deque>

extern "C" {
#include <vorbis/vorbisenc.h>
}

#include "ogg_utils.h"

#include "buffer.h"

namespace easymedia {

class VorbisEncoder : public AudioEncoder {
public:
  VorbisEncoder(const char *param);
  virtual ~VorbisEncoder();
  static const char *GetCodecName() { return "libvorbisenc"; }
  virtual bool Init() override { return true; }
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
  int Encode(const uint8_t *pcm, int samples);
  std::mutex mutex;
  bool started = false;
  bool ready = false;
  bool drained = false;
  bool have_origin = false;
  int64_t origin = 0;
  vorbis_info vi;    /* struct that stores all the static vorbis bitstream
                        settings */
  vorbis_comment vc; /* struct that stores all the user comments */

  vorbis_dsp_state vd;
  vorbis_block vb;

  std::deque<std::shared_ptr<MediaBuffer>> cached_ogg_packets;
  static const int MAX_CACHED_SIZE = 8;
  static const uint32_t gBufferFlag = MediaBuffer::kBuildinLibvorbisenc;
};

VorbisEncoder::VorbisEncoder(const char *param _UNUSED) {
  codec_type = CODEC_TYPE_VORBIS;
  vorbis_info_init(&vi);
  vorbis_comment_init(&vc);
  memset(&vd, 0, sizeof(vd));
  memset(&vb, 0, sizeof(vb));
}

VorbisEncoder::~VorbisEncoder() {
  vorbis_block_clear(&vb);
  vorbis_dsp_clear(&vd);
  vorbis_comment_clear(&vc);
  vorbis_info_clear(&vi);
}

static int __ogg_packet_free(void *p) {
  return ogg_packet_free((ogg_packet *)p);
}

bool VorbisEncoder::InitConfig(const MediaConfig &cfg) {
  std::lock_guard<std::mutex> lock(mutex);
  if (started || !vi.codec_setup)
    return false;
  const AudioConfig &ac = cfg.aud_cfg;
  const SampleInfo &si = ac.sample_info;
  if (si.fmt != SAMPLE_FMT_S16 || si.channels <= 0 || si.channels > 255 ||
      si.sample_rate <= 0 || si.nb_samples < 0 || !std::isfinite(ac.quality) ||
      ac.quality < -0.1f || ac.quality > 1.0f)
    return false;
  started = true;
  // set vbr
  int ret =
      vorbis_encode_init_vbr(&vi, si.channels, si.sample_rate, ac.quality);
  if (ret) {
    RKMEDIA_LOGI("vorbis_encode_init_vbr failed, ret = %d\n", ret);
    return false;
  }
  vorbis_comment_add_tag(&vc, "Encoder", GetCodecName());
  ret = vorbis_analysis_init(&vd, &vi);
  if (ret) {
    RKMEDIA_LOGI("vorbis_analysis_init failed, ret = %d\n", ret);
    return false;
  }
  ret = vorbis_block_init(&vd, &vb);
  if (ret) {
    RKMEDIA_LOGI("vorbis_block_init failed, ret = %d\n", ret);
    return false;
  }
  ogg_packet header;
  ogg_packet header_comm;
  ogg_packet header_code;
  ret =
      vorbis_analysis_headerout(&vd, &vc, &header, &header_comm, &header_code);
  if (ret) {
    RKMEDIA_LOGI("vorbis_analysis_headerout failed, ret = %d\n", ret);
    return false;
  }
  std::list<ogg_packet> ogg_packets;
  ogg_packets.push_back(header);
  ogg_packets.push_back(header_comm);
  ogg_packets.push_back(header_code);
  auto extradata = PackOggPackets(ogg_packets);
  if (extradata) {
    extradata->SetUserFlag(gBufferFlag);
    SetExtraData(extradata);
  } else {
    RKMEDIA_LOGI("PackOggPackets failed\n");
    return false;
  }
  ready = AudioEncoder::InitConfig(cfg);
  return ready;
}

int VorbisEncoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  std::lock_guard<std::mutex> lock(mutex);
  if (!ready)
    return -EINVAL;
  const bool empty = !input || !input->IsValid();
  if (drained)
    return empty ? 0 : -EPIPE;
  if (input && (!empty || !input->IsEOF())) {
    if (input->GetType() != Type::Audio ||
        input->GetSampleFormat() != SAMPLE_FMT_S16)
      return -EINVAL;
    const SampleInfo &info =
        std::static_pointer_cast<SampleBuffer>(input)->GetSampleInfo();
    const size_t stride = vi.channels * 2;
    const size_t bytes = input->GetValidSize();
    if (info.channels != vi.channels || info.sample_rate != vi.rate ||
        info.nb_samples < 0 || bytes > input->GetSize() || bytes % stride ||
        bytes / stride != static_cast<size_t>(info.nb_samples) ||
        (bytes && !input->GetPtr()))
      return -EINVAL;
    if (bytes && cached_ogg_packets.size() >= MAX_CACHED_SIZE)
      return -EAGAIN;
    if (bytes && !have_origin) {
      origin = input->GetUSTimeStamp();
      have_origin = true;
    }
    const uint8_t *pcm = static_cast<const uint8_t *>(input->GetPtr());
    for (int left = info.nb_samples; left > 0;) {
      const int count = std::min(left, 4096);
      int ret = Encode(pcm, count);
      if (ret < 0) {
        ready = false;
        return ret;
      }
      pcm += count * stride;
      left -= count;
    }
  }
  if (!empty && !input->IsEOF())
    return 0;
  int ret = Encode(nullptr, 0);
  drained = ret == 0;
  ready = drained;
  return ret;
}

int VorbisEncoder::Encode(const uint8_t *pcm, int samples) {
  if (samples) {
    float **channels = vorbis_analysis_buffer(&vd, samples);
    if (!channels)
      return -ENOMEM;
    for (int i = 0; i < samples; ++i) {
      for (int ch = 0; ch < vi.channels; ++ch, pcm += 2) {
        // S16LE can be unaligned. Shift unsigned bytes, then sign-extend.
        const int value = pcm[0] | (pcm[1] << 8);
        channels[ch][i] = (value >= 32768 ? value - 65536 : value) / 32768.f;
      }
    }
  }
  int ret = vorbis_analysis_wrote(&vd, samples);
  if (ret < 0)
    return -EIO;
  ogg_packet op;
  while ((ret = vorbis_analysis_blockout(&vd, &vb)) == 1) {
    if ((ret = vorbis_analysis(&vb, NULL)) < 0)
      break;
    if ((ret = vorbis_bitrate_addblock(&vb)) < 0)
      break;
    while ((ret = vorbis_bitrate_flushpacket(&vd, &op)) == 1) {
      if (op.granulepos < 0 || op.granulepos > INT64_MAX / 1000000)
        return -EOVERFLOW;
      const int64_t offset = op.granulepos * 1000000 / vi.rate;
      if (origin > INT64_MAX - offset)
        return -EOVERFLOW;
      ogg_packet *new_packet = ogg_packet_clone(op);
      if (!new_packet)
        return -ENOMEM;
      std::shared_ptr<MediaBuffer> buffer =
          std::make_shared<MediaBuffer>(new_packet->packet, new_packet->bytes,
                                        -1, new_packet, __ogg_packet_free);
      buffer->SetValidSize(op.bytes);
      buffer->SetType(Type::Audio);
      buffer->SetUSTimeStamp(origin + offset);
      buffer->SetEOF(op.e_o_s);
      buffer->SetUserFlag(gBufferFlag);
      cached_ogg_packets.push_back(buffer);
    }
    if (ret < 0) {
      RKMEDIA_LOGI("vorbis_bitrate_flushpacket failed\n");
      break;
    }
  }

  if (ret < 0) {
    RKMEDIA_LOGI("error getting available ogg packets, ret = %d\n", ret);
    return -1;
  }

  return 0;
}

// output: userdata is the ogg_packet while ptr is the ogg_packet.packet.
std::shared_ptr<MediaBuffer> VorbisEncoder::FetchOutput() {
  std::lock_guard<std::mutex> lock(mutex);
  if (cached_ogg_packets.empty()) {
    errno = drained ? 0 : EAGAIN;
    return nullptr;
  }
  auto buffer = cached_ogg_packets.front();
  cached_ogg_packets.pop_front();
  return buffer;
}

DEFINE_AUDIO_ENCODER_FACTORY(VorbisEncoder)
const char *FACTORY(VorbisEncoder)::ExpectedInputDataType() {
  return AUDIO_PCM_S16;
}
const char *FACTORY(VorbisEncoder)::OutPutDataType() { return AUDIO_VORBIS; }

} // namespace easymedia
