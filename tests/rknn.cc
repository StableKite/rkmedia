// Optional RK3588 test with the SDK's 224x224 MobileNet v1 model.
#include "buffer.h"
#include "check.h"
#include "filter.h"
#include <rknn_api.h>

using namespace easymedia;

int main(int argc, char **argv) {
  CHECK(argc == 2);
  std::string params = "path=" + std::string(argv[1]) +
                       "\ntensor_type=nn:uint8\ntensor_fmt=NHWC\n"
                       "rknn_output_want_float=1\n";
  auto filter = REFLECTOR(Filter)::Create<Filter>("rknn", params.c_str());
  CHECK(filter);
  ImageInfo info = {PIX_FMT_RGB888, 224, 224, 224, 224};
  auto in = std::make_shared<ImageBuffer>(
      MediaBuffer::Alloc2(CalPixFmtSize(info)), info);
  CHECK(in->GetPtr());
  std::vector<unsigned char> first;
  for (int i = 0; i < 3; ++i) {
    auto out = std::make_shared<MediaBuffer>();
    memset(in->GetPtr(), i == 1 ? 255 : 0, in->GetSize());
    in->SetUSTimeStamp(100 + i);
    CHECK(filter->Process(in, out) == 0);
    CHECK(out->GetUSTimeStamp() == 100 + i && out->GetValidSize() == 1);
    auto result = static_cast<rknn_output *>(out->GetPtr());
    CHECK(result && result->buf && result->size >= 1000 * sizeof(float));
    const auto *bytes = static_cast<const unsigned char *>(result->buf);
    if (!i)
      first.assign(bytes, bytes + result->size);
    CHECK(result->size == first.size());
    CHECK((memcmp(bytes, first.data(), first.size()) == 0) == (i != 1));
  }
  printf("RKNN MobileNet: 3 inferences, %zu output bytes each\n", first.size());
}
