// Real RKMedia and MPP. Pass a 128x96 baseline 4:2:0 JPEG and its NV12 reference.
#include "buffer.h"
#include "check.h"
#include "decoder.h"
#include "rkmedia_api.h"

#include <cstring>
#include <fstream>
#include <iterator>

using namespace easymedia;
namespace {
constexpr int64_t pts = (1LL << 42) + 71;
constexpr size_t bytes = 128 * 96 * 3 / 2;
using Bytes = std::vector<unsigned char>;

Bytes Read(const char *path) {
  std::ifstream input(path, std::ios::binary);
  CHECK(input);
  return Bytes(std::istreambuf_iterator<char>(input), {});
}

void Public(const Bytes &jpeg, const Bytes &ref, bool device) {
  const auto original = jpeg;
  Bytes guard(bytes + 2, 0x5a);
  JpegDecodeResult result = {};
  auto call = [&](size_t length, size_t capacity) {
    int status = DecodeJpegToNv12(jpeg.data(), length, pts, guard.data() + 1,
                                  capacity, result);
    CHECK(result.error == status);
    CHECK(jpeg == original);
    return status;
  };
  CHECK(DecodeJpegToNv12(nullptr, 0, pts, nullptr, 0, result) == -EINVAL);
  CHECK(DecodeJpegToNv12(jpeg.data(), jpeg.size(), pts, nullptr, 0, result)
        == -ENOSPC);
  CHECK(result.bytes == bytes && result.pts == pts);
  CHECK(call(jpeg.size(), bytes - 1) == -ENOSPC);
  CHECK(result.bytes == bytes && result.pts == pts);
  CHECK(call(jpeg.size() - 2, bytes) == -EINVAL);
  CHECK(!result.bytes);
  CHECK(guard == Bytes(bytes + 2, 0x5a));
  CHECK(!call(jpeg.size(), bytes));
  CHECK(result.width == 128 && result.height == 96 && result.bytes == bytes);
  CHECK(result.y_stride == 128 && result.uv_stride == 128 && result.pts == pts);
  CHECK(device ? result.backend <= 1 : result.backend == 2);
  CHECK(guard.front() == 0x5a && guard.back() == 0x5a);
  CHECK(!memcmp(guard.data() + 1, ref.data(), bytes));
  printf("Public JPEG backend=%u, %zu bytes, pts=%lld\n", result.backend,
         result.bytes, static_cast<long long>(result.pts));
}

void Direct(Bytes &jpeg, const Bytes &ref) {
  const char *args = KEY_INPUTDATATYPE "=" IMAGE_JPEG "\n"
                     KEY_OUTPUTDATATYPE "=" IMAGE_NV12 "\n"
                     KEY_MPP_SPLIT_MODE "=0\n";
  auto decoder = REFLECTOR(Decoder)::Create<VideoDecoder>("rkmpp", args);
  CHECK(decoder);
  auto in = std::make_shared<MediaBuffer>(jpeg.data(), jpeg.size());
  in->SetUSTimeStamp(pts);
  in->SetValidSize(jpeg.size());
  std::shared_ptr<MediaBuffer> frame = std::make_shared<ImageBuffer>();
  CHECK(!decoder->Process(in, frame));
  auto image = std::static_pointer_cast<ImageBuffer>(frame);
  CHECK(image->GetPixelFormat() == PIX_FMT_NV12 && image->GetWidth() == 128);
  CHECK(image->GetHeight() == 96 && image->GetVirWidth() == 128);
  CHECK(image->GetVirHeight() == 96 && image->GetValidSize() == bytes);
  CHECK(image->GetUSTimeStamp() == pts && !image->IsEOF());
  CHECK(image->GetPtr() && image->GetFD() == -1);
  CHECK(!memcmp(image->GetPtr(), ref.data(), bytes));
  auto short_buffer = MediaBuffer::Alloc(bytes - 1);
  CHECK(short_buffer && short_buffer->GetPtr());
  std::shared_ptr<MediaBuffer> small = std::make_shared<ImageBuffer>(*short_buffer);
  CHECK(decoder->Process(in, small) == -ENOSPC && !small->IsValid());
  Bytes guard(bytes, 0xa5);
  std::shared_ptr<MediaBuffer> dest =
      std::make_shared<ImageBuffer>(MediaBuffer(guard.data(), guard.size()));
  in->SetValidSize(jpeg.size() + 1);
  CHECK(decoder->Process(in, dest) == -EINVAL);
  in->SetValidSize(jpeg.size() - 2);
  CHECK(decoder->Process(in, dest) < 0);
  CHECK(!dest->IsValid() && guard == Bytes(bytes, 0xa5));
  in->SetValidSize(jpeg.size());
  in->SetUSTimeStamp(pts + 1);
  in->SetEOF(true);
  CHECK(!decoder->Process(in, dest));
  CHECK(dest->GetUSTimeStamp() == pts + 1 && dest->IsEOF());
  CHECK(dest->GetPtr() == guard.data() && guard == ref);
  decoder.reset();
  CHECK(!memcmp(image->GetPtr(), ref.data(), bytes));
}

void Channel(const Bytes &jpeg, const Bytes &ref) {
  CHECK(!RK_MPI_SYS_Init());
  VDEC_CHN_ATTR_S attr = {};
  attr.enCodecType = RK_CODEC_TYPE_JPEG;
  attr.enDecodecMode = VIDEO_DECODEC_HADRWARE; // Select MPP.
  attr.enMode = VIDEO_MODE_FRAME;
  CHECK(!RK_MPI_VDEC_CreateChn(0, &attr));
  for (int i = 0; i < 3; ++i) {
    auto packet = RK_MPI_MB_CreateBuffer(jpeg.size(), RK_FALSE, 0);
    CHECK(packet && RK_MPI_MB_GetPtr(packet));
    memcpy(RK_MPI_MB_GetPtr(packet), jpeg.data(), jpeg.size());
    CHECK(!RK_MPI_MB_SetSize(packet, jpeg.size() - (i == 1 ? 2 : 0)));
    CHECK(!RK_MPI_MB_SetTimestamp(packet, pts + i));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VDEC, 0, packet));
    CHECK(!RK_MPI_MB_ReleaseBuffer(packet));
    if (i == 1)
      continue;
    auto frame = RK_MPI_SYS_GetMediaBuffer(RK_ID_VDEC, 0, 3000);
    CHECK(frame && RK_MPI_MB_GetTimestamp(frame) == RK_U64(pts + i));
    MB_IMAGE_INFO_S info = {};
    CHECK(!RK_MPI_MB_GetImageInfo(frame, &info));
    CHECK(info.enImgType == IMAGE_TYPE_NV12 && info.u32Width == 128);
    CHECK(info.u32Height == 96 && info.u32HorStride == 128);
    CHECK(info.u32VerStride == 96 && RK_MPI_MB_GetSize(frame) == bytes);
    CHECK(RK_MPI_MB_GetFD(frame) == -1);
    CHECK(!memcmp(RK_MPI_MB_GetPtr(frame), ref.data(), bytes));
    CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
  }
  CHECK(!RK_MPI_VDEC_DestroyChn(0));
}
} // namespace

int main(int argc, char **argv) {
  const bool device = argc == 4 && !strcmp(argv[3], "--device");
  CHECK(argc == 3 || device);
  auto jpeg = Read(argv[1]);
  auto ref = Read(argv[2]);
  CHECK(jpeg.size() > 2 && ref.size() == bytes);
  CHECK(jpeg[jpeg.size() - 2] == 0xff && jpeg.back() == 0xd9);
  Public(jpeg, ref, device);
  if (device) {
    puts("PASS public JPEG device decode");
    return 0;
  }
  Direct(jpeg, ref);
  Channel(jpeg, ref);
  puts("PASS direct and VDEC, 18432 NV12 bytes, PTS, EOS, truncated JPEG and recovery");
}
