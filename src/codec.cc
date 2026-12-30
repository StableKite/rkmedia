// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "codec.h"

#include <climits>
#include <cstring>

#include "buffer.h"
#include "utils.h"

namespace easymedia {

Codec::Codec() { memset(&config, 0, sizeof(config)); }

Codec::~Codec() {}

std::shared_ptr<MediaBuffer> Codec::GetExtraData(void **data, size_t *size) {
  if (data && size && extra_data) {
    *data = extra_data->GetPtr();
    *size = extra_data->GetValidSize();
  }
  return extra_data;
}

bool Codec::SetExtraData(void *data, size_t size, bool realloc) {
  if (!realloc) {
    if (!data && size)
      return false;
    // Do not repoint a buffer still held by a previously configured stream.
    auto view = std::make_shared<MediaBuffer>(data, size);
    if (extra_data && data && extra_data->GetPtr()) {
      auto offset = reinterpret_cast<uintptr_t>(data) -
                    reinterpret_cast<uintptr_t>(extra_data->GetPtr());
      if (offset < extra_data->GetSize()) {
        if (size > extra_data->GetSize() - offset)
          return false;
        // A slice of our own allocation must retain the backing storage.
        auto owner = extra_data->GetUserData();
        view->SetUserData(owner ? owner : extra_data);
      }
    }
    view->SetValidSize(size);
    extra_data = std::move(view);
    return true;
  }

  if (!data || size == 0)
    return false;

  auto extradata = MediaBuffer::Alloc(size);
  if (!extradata || extradata->GetSize() < size) {
    LOG_NO_MEMORY();
    return false;
  }
  memcpy(extradata->GetPtr(), data, size);
  extradata->SetValidSize(size);
  extra_data = extradata;
  return true;
}

bool Codec::Init() { return false; }

const uint8_t *find_nalu_startcode(const uint8_t *p, const uint8_t *end) {
  if (!p || !end || p >= end || end - p < 3)
    return end;
  const uint8_t *next = p + 2;
  while (next < end) {
    auto one = static_cast<const uint8_t *>(memchr(next, 1, end - next));
    if (!one)
      break;
    if (!one[-1] && !one[-2])
      return one - (one > p + 2 && !one[-3] ? 3 : 2);
    next = one + 1;
  }
  return end;
}

namespace {

// A unit includes its own three- or four-byte Annex B prefix. The next
// prefix may have a different size, even within the same access unit.
struct Unit {
  const uint8_t *begin;
  const uint8_t *end;
  int type;
};

class AnnexB {
public:
  AnnexB(const uint8_t *bytes, size_t size, bool is_hevc)
      : end(bytes + size), next(find_nalu_startcode(bytes, end)),
        hevc(is_hevc) {}

  bool Next(Unit &unit) {
    while (next < end) {
      auto begin = next;
      auto header = begin + (begin[2] == 1 ? 3 : 4);
      next = find_nalu_startcode(header, end);
      if (next - header < (hevc ? 2 : 1))
        continue;
      unit = {begin, next, hevc ? (*header >> 1) & 63 : *header & 31};
      return true;
    }
    return false;
  }

private:
  const uint8_t *end;
  const uint8_t *next;
  bool hevc;
};

using Units = std::list<std::shared_ptr<MediaBuffer>>;

Units SplitParameters(const uint8_t *data, size_t length, int64_t timestamp,
                      bool hevc) {
  Units result;
  if (!data || !length || length > PTRDIFF_MAX)
    return result;
  AnnexB reader(data, length, hevc);
  Unit unit;
  while (reader.Next(unit)) {
    if (hevc ? (unit.type < 32 || unit.type > 34)
             : (unit.type != 7 && unit.type != 8)) {
      // Skip optional access unit delimiters and supplemental information.
      if (hevc ? (unit.type == 35 || unit.type == 39 || unit.type == 40)
               : (unit.type == 9 || unit.type == 6))
        continue;
      break;
    }
    size_t size = unit.end - unit.begin;
    auto part = MediaBuffer::Alloc(size);
    if (!part)
      return {};
    memcpy(part->GetPtr(), unit.begin, size);
    part->SetValidSize(size);
    part->SetUserFlag(MediaBuffer::kExtraIntra);
    part->SetUSTimeStamp(timestamp);
    part->SetType(Type::Video);
    result.emplace_back(std::move(part));
  }
  return result;
}

constexpr uint64_t Mask(int type) { return uint64_t{1} << type; }

// Combined getters return a borrowed, contiguous range. Include intervening
// bytes rather than adding lengths of potentially non-adjacent units.
void *FindUnits(const std::shared_ptr<MediaBuffer> &mb, int &size,
                CodecType codec, uint64_t avc, uint64_t hevc,
                bool remainder = false) {
  size = 0;
  auto wanted = codec == CODEC_TYPE_H264   ? avc
                : codec == CODEC_TYPE_H265 ? hevc
                                           : 0;
  if (!wanted || !mb || !mb->GetPtr() || !mb->GetValidSize() ||
      mb->GetValidSize() > mb->GetSize() || mb->GetValidSize() > PTRDIFF_MAX)
    return nullptr;
  auto base = static_cast<uint8_t *>(mb->GetPtr());
  AnnexB reader(base, mb->GetValidSize(), codec == CODEC_TYPE_H265);
  Unit unit;
  const uint8_t *first = nullptr;
  while (reader.Next(unit)) {
    uint64_t bit = Mask(unit.type);
    if (!(wanted & bit))
      continue;
    if (!first)
      first = unit.begin;
    wanted &= ~bit;
    if (remainder || !wanted) {
      auto last = remainder ? base + mb->GetValidSize() : unit.end;
      if (last - first > INT_MAX)
        break;
      size = static_cast<int>(last - first);
      return const_cast<uint8_t *>(first);
    }
  }
  return nullptr;
}

} // namespace

std::list<std::shared_ptr<MediaBuffer>>
split_h264_separate(const uint8_t *buffer, size_t length, int64_t timestamp) {
  return SplitParameters(buffer, length, timestamp, false);
}

std::list<std::shared_ptr<MediaBuffer>>
split_h265_separate(const uint8_t *buffer, size_t length, int64_t timestamp) {
  return SplitParameters(buffer, length, timestamp, true);
}

void *GetVpsFromBuffer(std::shared_ptr<MediaBuffer> &mb, int &size,
                       CodecType codec) {
  return FindUnits(mb, size, codec, 0, Mask(32));
}

void *GetSpsFromBuffer(std::shared_ptr<MediaBuffer> &mb, int &size,
                       CodecType codec) {
  return FindUnits(mb, size, codec, Mask(7), Mask(33));
}

void *GetPpsFromBuffer(std::shared_ptr<MediaBuffer> &mb, int &size,
                       CodecType codec) {
  return FindUnits(mb, size, codec, Mask(8), Mask(34));
}

void *GetSpsPpsFromBuffer(std::shared_ptr<MediaBuffer> &mb, int &size,
                          CodecType codec) {
  return FindUnits(mb, size, codec, Mask(7) | Mask(8), Mask(33) | Mask(34));
}

void *GetVpsSpsPpsFromBuffer(std::shared_ptr<MediaBuffer> &mb, int &size,
                             CodecType codec) {
  return FindUnits(mb, size, codec, 0, Mask(32) | Mask(33) | Mask(34));
}

void *GetSeiFromBuffer(std::shared_ptr<MediaBuffer> &mb, int &size,
                       CodecType codec) {
  return FindUnits(mb, size, codec, Mask(6), Mask(39));
}

void *GetIntraFromBuffer(std::shared_ptr<MediaBuffer> &mb, int &size,
                         CodecType codec) {
  // HEVC random-access pictures include BLA, both IDR variants and CRA.
  return FindUnits(
      mb, size, codec, Mask(5),
      Mask(16) | Mask(17) | Mask(18) | Mask(19) | Mask(20) | Mask(21), true);
}

} // namespace easymedia
