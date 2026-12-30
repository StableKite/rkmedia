#include "buffer.h"
#include "check.h"
#include "codec.h"

#include <algorithm>
#include <cstring>

using namespace easymedia;

static std::shared_ptr<MediaBuffer> Wrap(uint8_t *bytes, size_t length) {
  auto mb = std::make_shared<MediaBuffer>(bytes, length);
  mb->SetValidSize(length);
  return mb;
}

static void AVC() {
  uint8_t bytes[] = {0, 0, 0, 1, 0x67, 55, 0, 0, 1, 0x68, 32,
                     0, 0, 0, 1, 0x06, 33, 0, 0, 1, 0x65, 34};
  auto mb = Wrap(bytes, sizeof(bytes));
  int size = 0;
  CHECK(GetSpsFromBuffer(mb, size, CODEC_TYPE_H264) == bytes && size == 6);
  CHECK(GetPpsFromBuffer(mb, size, CODEC_TYPE_H264) == bytes + 6 && size == 5);
  CHECK(GetSeiFromBuffer(mb, size, CODEC_TYPE_H264) == bytes + 11 && size == 6);
  CHECK(GetIntraFromBuffer(mb, size, CODEC_TYPE_H264) == bytes + 17 &&
        size == 5);
  CHECK(GetSpsPpsFromBuffer(mb, size, CODEC_TYPE_H264) == bytes && size == 11);
  CHECK(!GetVpsFromBuffer(mb, size, CODEC_TYPE_H264) && !size);
  auto parts = split_h264_separate(bytes, sizeof(bytes), 123);
  CHECK(parts.size() == 2);
  CHECK(parts.front()->GetValidSize() == 6 &&
        parts.back()->GetValidSize() == 5);
  CHECK(!memcmp(parts.back()->GetPtr(), bytes + 6, 5));
  CHECK(parts.front()->GetUSTimeStamp() == 123);

  // The combined view includes the intervening SEI so the PPS is complete.
  bytes[9] = 6;
  bytes[15] = 0x68;
  CHECK(GetSpsPpsFromBuffer(mb, size, CODEC_TYPE_H264) == bytes && size == 17);
}

static void HEVC() {
  uint8_t bytes[] = {0, 0, 1, 64, 1, 42, 0, 0, 0, 1,  66, 1,  43,
                     0, 0, 1, 68, 1, 44, 0, 0, 1, 78, 1,  45, 0,
                     0, 0, 1, 40, 1, 46, 0, 0, 1, 2,  1,  47};
  auto mb = Wrap(bytes, sizeof(bytes));
  int size = 0;
  CHECK(GetVpsFromBuffer(mb, size, CODEC_TYPE_H265) == bytes && size == 6);
  CHECK(GetSpsFromBuffer(mb, size, CODEC_TYPE_H265) == bytes + 6 && size == 7);
  CHECK(GetPpsFromBuffer(mb, size, CODEC_TYPE_H265) == bytes + 13 && size == 6);
  CHECK(GetVpsSpsPpsFromBuffer(mb, size, CODEC_TYPE_H265) == bytes &&
        size == 19);
  CHECK(GetSeiFromBuffer(mb, size, CODEC_TYPE_H265) == bytes + 19 && size == 6);
  for (int type : {19, 20, 21}) {
    bytes[29] = type * 2;
    CHECK(GetIntraFromBuffer(mb, size, CODEC_TYPE_H265) == bytes + 25);
    CHECK(size == static_cast<int>(sizeof(bytes) - 25));
  }
  auto parts = split_h265_separate(bytes, sizeof(bytes), 456);
  CHECK(parts.size() == 3);
  for (auto &part : parts) {
    CHECK(part->GetType() == Type::Video);
    CHECK(part->GetUserFlag() == MediaBuffer::kExtraIntra);
    CHECK(part->GetUSTimeStamp() == 456);
  }
  CHECK(parts.back()->GetValidSize() == 6);
}

static void Boundaries() {
  CHECK(!find_nalu_startcode(nullptr, nullptr));
  CHECK(split_h264_separate(nullptr, 0, 0).empty());
  CHECK(split_h265_separate(nullptr, 0, 0).empty());
  int size = -1;
  std::shared_ptr<MediaBuffer> empty;
  CHECK(!GetIntraFromBuffer(empty, size, CODEC_TYPE_H264) && !size);
  uint8_t header[] = {0, 0, 1, 0x67, 0, 0, 1};
  for (size_t length = 0; length < sizeof(header); ++length) {
    auto mb = MediaBuffer::Alloc(std::max<size_t>(1, length));
    CHECK(mb);
    memcpy(mb->GetPtr(), header, length);
    mb->SetValidSize(length);
    CHECK(!GetPpsFromBuffer(mb, size, CODEC_TYPE_H264) && !size);
    CHECK(!GetIntraFromBuffer(mb, size, CODEC_TYPE_H265) && !size);
    CHECK(!GetVpsSpsPpsFromBuffer(mb, size, CODEC_TYPE_H265) && !size);
    mb->SetValidSize(mb->GetSize() + 1);
    CHECK(!GetSpsFromBuffer(mb, size, CODEC_TYPE_H264) && !size);
  }
  uint8_t padded[100];
  for (int prefix : {3, 4}) {
    for (int i = 0; i <= 63; ++i) {
      memset(padded, 3, sizeof(padded));
      memset(padded + i, 0, prefix - 1);
      padded[i + prefix - 1] = 1;
      for (int j = 0; j < prefix; ++j)
        CHECK(find_nalu_startcode(padded, padded + i + j) == padded + i + j);
      CHECK(find_nalu_startcode(padded, padded + i + prefix) == padded + i);
      CHECK(find_nalu_startcode(padded, padded + sizeof(padded)) == padded + i);
    }
  }
}

#ifdef TEST_NATIVE_CODEC
class TestCodec final : public Codec {
public:
  bool Init() override { return true; }
  int Process(const std::shared_ptr<MediaBuffer> &,
              std::shared_ptr<MediaBuffer> &,
              std::shared_ptr<MediaBuffer>) override {
    return -1;
  }
  int SendInput(const std::shared_ptr<MediaBuffer> &) override { return -1; }
  std::shared_ptr<MediaBuffer> FetchOutput() override { return nullptr; }
};

static void ExtraData() {
  TestCodec codec;
  uint8_t input[] = {11, 12, 13, 14};
  CHECK(codec.SetExtraData(input, sizeof(input)));
  void *data = nullptr;
  size_t size = 0;
  auto first = codec.GetExtraData(&data, &size);
  CHECK(first && data != input && size == sizeof(input));
  auto slice = static_cast<uint8_t *>(data) + 1;
  CHECK(!codec.SetExtraData(nullptr, 1, false));
  CHECK(!codec.SetExtraData(slice, size, false));
  CHECK(codec.GetExtraData() == first);
  CHECK(codec.SetExtraData(slice, size - 1, false));
  CHECK(first->GetPtr() == data && first->GetValidSize() == size);
  first.reset();
  auto second = codec.GetExtraData();
  CHECK(second->GetPtr() == slice && second->GetValidSize() == 3);
  CHECK(codec.SetExtraData(input, 2, false));
  CHECK(codec.GetExtraData()->GetPtr() == input);
  CHECK(!memcmp(second->GetPtr(), input + 1, 3));
}
#endif

int main() {
#ifdef TEST_NATIVE_CODEC
  ExtraData();
#endif
  AVC();
  HEVC();
  Boundaries();
}
