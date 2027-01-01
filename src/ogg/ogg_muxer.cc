// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "muxer.h"

#include <cerrno>
#include <climits>
#include <cstring>
#include <vector>

#include "ogg_utils.h"

namespace easymedia {

class OggMuxer : public Muxer {
public:
  explicit OggMuxer(const char *param) : Muxer(param) {}
  static const char *GetMuxName() { return "liboggmuxer"; }
  bool Init() override { return true; }
  bool NewMuxerStream(const MediaConfig &mc,
                      const std::shared_ptr<MediaBuffer> &extra,
                      int &stream_no) override;
  std::shared_ptr<MediaBuffer> WriteHeader(int stream_no) override;
  std::shared_ptr<MediaBuffer> Write(std::shared_ptr<MediaBuffer> data,
                                     int stream_no) override;

private:
  struct Track {
    ogg_stream_state os = {};
    int rate = 0;
    bool header_written = false;
    bool have_origin = false;
    int64_t origin = 0;
    int64_t granule = 0;
    ~Track() { ogg_stream_clear(&os); }
  };
  std::map<int, Track> streams;
  int stream_number = 0;

  std::shared_ptr<MediaBuffer> Pages(int id, Track &track, bool flush);
  std::shared_ptr<MediaBuffer> Fail(int id) {
    streams.erase(id);
    errno = EIO;
    return nullptr;
  }
};

bool OggMuxer::NewMuxerStream(const MediaConfig &mc,
                              const std::shared_ptr<MediaBuffer> &extra,
                              int &stream_no) {
  stream_no = -1;
  std::list<ogg_packet> headers;
  if (stream_number == INT_MAX || !extra ||
      !(extra->GetUserFlag() & MediaBuffer::kBuildinLibvorbisenc) ||
      extra->GetValidSize() > extra->GetSize() ||
      extra->GetValidSize() > INT_MAX ||
      !UnpackOggData(extra->GetPtr(), extra->GetValidSize(), headers) ||
      headers.size() != 3)
    return false;
  // Identification, comment and setup packets must precede audio data.
  int tag = 1;
  for (const auto &p : headers) {
    if (p.bytes < 7 || p.packet[0] != tag || memcmp(p.packet + 1, "vorbis", 6) ||
        p.e_o_s || (p.b_o_s != 0) != (tag == 1))
      return false;
    tag += 2;
  }
  const int rate = mc.aud_cfg.sample_info.sample_rate;
  if (rate <= 0 || rate > 1000000 || headers.front().bytes < 30)
    return false;
  const auto *id = headers.front().packet;
  if (id[11] != mc.aud_cfg.sample_info.channels)
    return false;
  for (int i = 0; i < 4; ++i)
    if (id[12 + i] != ((rate >> (8 * i)) & 255))
      return false;

  int index = stream_number + 1;
  Track &track = streams[index];
  track.rate = rate;
  if (ogg_stream_init(&track.os, index)) {
    streams.erase(index);
    return false;
  }
  for (auto &p : headers) {
    if (ogg_stream_packetin(&track.os, &p)) {
      streams.erase(index);
      return false;
    }
  }
  stream_no = stream_number = index;
  return true;
}

std::shared_ptr<MediaBuffer> OggMuxer::Pages(int id, Track &track, bool flush) {
  ogg_page page;
  std::shared_ptr<std::vector<uint8_t>> bytes;
  bool eos = false;
  while (!eos) {
    int ret = flush ? ogg_stream_flush(&track.os, &page)
                    : ogg_stream_pageout(&track.os, &page);
    if (!ret)
      break;
    if (ret < 0)
      return Fail(id);
    if (!bytes)
      bytes = std::make_shared<std::vector<uint8_t>>();
    bytes->insert(bytes->end(), page.header, page.header + page.header_len);
    if (page.body_len)
      bytes->insert(bytes->end(), page.body, page.body + page.body_len);
    eos = ogg_page_eos(&page);
  }
  if (!bytes) {
    errno = EAGAIN; // waiting for enough packets to fill a page
    return nullptr;
  }

  auto len = bytes->size();
  auto ptr = bytes->data();
  if (io_output && io_output->Write(ptr, 1, len) != len)
    return Fail(id);
  if (m_write_callback_func &&
      (len > INT_MAX || m_write_callback_func(m_handler, ptr, len) !=
                            static_cast<int>(len)))
    return Fail(id);
  auto output = std::make_shared<MediaBuffer>(ptr, len);
  output->SetUserData(bytes);
  output->SetValidSize(len);
  output->SetEOF(eos);
  if (eos)
    streams.erase(id);
  return output;
}

std::shared_ptr<MediaBuffer> OggMuxer::WriteHeader(int stream_no) {
  auto it = streams.find(stream_no);
  if (it == streams.end() || it->second.header_written) {
    errno = EINVAL;
    return nullptr;
  }
  it->second.header_written = true;
  return Pages(stream_no, it->second, true);
}

std::shared_ptr<MediaBuffer> OggMuxer::Write(std::shared_ptr<MediaBuffer> data,
                                             int stream_no) {
  auto it = streams.find(stream_no);
  if (it == streams.end() || !it->second.header_written) {
    errno = EINVAL;
    return nullptr;
  }
  Track &track = it->second;
  ogg_packet packet = {};
  packet.e_o_s = !data || data->IsEOF();
  if (data && data->IsValid()) {
    if (!(data->GetUserFlag() & MediaBuffer::kBuildinLibvorbisenc) ||
        !data->GetPtr() || data->GetValidSize() > data->GetSize() ||
        data->GetValidSize() > INT_MAX) {
      errno = EINVAL;
      return nullptr;
    }
    packet.packet = static_cast<unsigned char *>(data->GetPtr());
    packet.bytes = data->GetValidSize();
    // The encoder's first packet has granule zero. Recover sample counts
    // from its relative microsecond clock without accumulating rounding.
    int64_t ts = data->GetUSTimeStamp();
    if (!track.have_origin) {
      track.have_origin = true;
      track.origin = ts;
    }
    uint64_t delta = static_cast<uint64_t>(ts) - track.origin;
    if (ts < track.origin || delta > (INT64_MAX - 999999ULL) / track.rate) {
      errno = EINVAL;
      return nullptr;
    }
    int64_t granule = (delta * track.rate + 999999) / 1000000;
    if (granule < track.granule) {
      errno = EINVAL;
      return nullptr;
    }
    track.granule = granule;
  } else if (!packet.e_o_s) {
    errno = EINVAL;
    return nullptr;
  }
  packet.granulepos = track.granule;
  if (ogg_stream_packetin(&track.os, &packet))
    return Fail(stream_no);
  return Pages(stream_no, track, false);
}

DEFINE_COMMON_MUXER_FACTORY(OggMuxer)
const char *FACTORY(OggMuxer)::ExpectedInputDataType() { return AUDIO_VORBIS; }
const char *FACTORY(OggMuxer)::OutPutDataType() { return STREAM_OGG; }

} // namespace easymedia
