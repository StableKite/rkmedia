// Real RKAP hardware test. No test doubles or physical microphone required.
#include "buffer.h"
#include "check.h"
#include "filter.h"
#include "media_type.h"

using namespace easymedia;

int main() {
  const char *params = "sample_rate=16000\nframe_num=320\nchannel_num=1\n"
                       "sample_format=" AUDIO_PCM_S16 "\n";
  auto filter = REFLECTOR(Filter)::Create<Filter>("ANR", params);
  auto input = MediaBuffer::Alloc(640);
  CHECK(input && filter);
  input->SetValidSize(640);
  auto output = std::make_shared<MediaBuffer>();
  auto data = static_cast<short *>(input->GetPtr());
  bool nonzero = false;
  unsigned seed = 42;
  for (int n = 0; n < 100; ++n) {
    for (int i = 0; i < 320; ++i) {
      seed = 1664525u * seed + 1013904223u;
      data[i] = (i % 40 - 20) * 400 + static_cast<int>(seed >> 22) - 512;
    }
    input->SetUSTimeStamp(n * 20000LL);
    CHECK(!filter->Process(input, output));
    CHECK(output && output->GetPtr() && output->GetValidSize() == 640);
    CHECK(output->GetUSTimeStamp() == input->GetUSTimeStamp());
    auto processed = static_cast<const short *>(output->GetPtr());
    for (int i = 0; i < 320; ++i)
      nonzero |= processed[i] != 0;
  }
  CHECK(nonzero);
  int enable = 0;
  CHECK(!filter->IoCtrl(S_ANR_ON, &enable));
  CHECK(!filter->Process(input, output));
  CHECK(!memcmp(input->GetPtr(), output->GetPtr(), 640));
}
