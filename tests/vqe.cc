// Test the adapter independently of the proprietary signal processing code.
// Nothing in this executable is linked into the library.
#include "check.h"
#include "key_string.h"
#include "src/stream/audio/rk_audio.h"
#ifdef TEST_AUDIO_FILTERS
#include "buffer.h"
#include "filter.h"
#include "media_type.h"
#endif

#include <RKAP_3A.h>
#include <RKAP_ANR.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

using namespace easymedia;

struct Algorithm {
  int samples;
  bool talk;
};
static std::atomic<int> alive{0};
static bool fail_init, fail_process;

extern "C" RKAP_Handle RKAP_ANR_Init(RKAP_ANR_State *state) {
  CHECK(state->swSampleRate == 16000);
  CHECK(state->fNoiseFactor == 0.98f);
  CHECK(state->fGmin == (state->swFrameLen == 160 ? -30.5f : -30.0f));
  if (fail_init)
    return nullptr;
  ++alive;
  return new Algorithm{state->swFrameLen, false};
}

extern "C" RKAP_Handle RKAP_3A_Init(RKAP_AEC_State *state,
                                    RKAP_AEC_TRANS_ENUM direction) {
  CHECK(state->swSampleRate == 16000 && state->swFrameLen == 256);
  CHECK(!strcmp(state->pathPara, "config.bin"));
  ++alive;
  return new Algorithm{state->swFrameLen, direction == AEC_TX_TYPE};
}

extern "C" void RKAP_ANR_Destroy(RKAP_Handle handle) {
  CHECK(handle);
  delete static_cast<Algorithm *>(handle);
  --alive;
}

extern "C" void RKAP_3A_Destroy(RKAP_Handle handle) {
  RKAP_ANR_Destroy(handle);
}

extern "C" int RKAP_ANR_Process(RKAP_Handle handle, short *input, short *out) {
  if (fail_process)
    return -1;
  for (int i = 0; i < static_cast<Algorithm *>(handle)->samples; ++i)
    out[i] = input[i] + 1;
  return 0;
}

extern "C" int RKAP_3A_Process(RKAP_Handle handle, short *input, short *ref,
                               short *out) {
  auto algorithm = static_cast<Algorithm *>(handle);
  CHECK(algorithm->talk == (ref != nullptr));
  for (int i = 0; i < algorithm->samples; ++i)
    out[i] = input[i] - (ref ? ref[i] : 1);
  return 0;
}

class Pcm : public Stream {
public:
  std::vector<short> sent;
  size_t cursor = 0;
  size_t limit = SIZE_MAX;
  int Open() override { return 0; }
  int Close() override { return 0; }
  int Seek(int64_t, int) override { return -1; }
  long Tell() override { return -1; }
  size_t Read(void *data, size_t width, size_t frames) override {
    auto out = static_cast<short *>(data);
    frames = std::min(frames, limit);
    for (size_t i = 0; i < frames; ++i) {
      *out++ = cursor++ % 5000;
      if (width == 4)
        *out++ = 6000;
    }
    return frames;
  }
  size_t Write(const void *data, size_t width, size_t frames) override {
    auto values = static_cast<const short *>(data);
    sent.insert(sent.end(), values, values + frames * width / sizeof(short));
    return frames;
  }
};

using Params = std::map<std::string, std::string>;
static const Params record = {{KEY_VQE_ENABLE, "1"},
                              {KEY_VQE_MODE, "1"},
                              {KEY_VQE_FRAME_SAMPLE, "160"},
                              {KEY_ANR_NOISE_FACTOR, "0.98"},
                              {KEY_ANR_GMIN, "-30.5"}};
static const SampleInfo mono = {SAMPLE_FMT_S16, 1, 16000, 127};
static const SampleInfo stereo = {SAMPLE_FMT_S16, 2, 16000, 127};

static void Capture() {
  Pcm pcm;
  AudioVqe ai(true);
  CHECK(ai.Configure(mono, AI_LAYOUT_NORMAL, record));
  short out[127];
  pcm.limit = 90;
  CHECK(ai.Read(pcm, out, 127) == 0);
  pcm.limit = SIZE_MAX;
  for (size_t n = 0; n < 100; ++n) {
    CHECK(ai.Read(pcm, out, 127) == 127);
    for (size_t i = 0; i < 127; ++i)
      CHECK(out[i] == static_cast<short>((n * 127 + i) % 5000 + 1));
  }
  int off = 0, on = 1;
  CHECK(ai.Control(S_VQE_ENABLE, &on) < 0);
  CHECK(!ai.Control(S_VQE_ENABLE, &off) && alive == 0);
  fail_init = true;
  CHECK(ai.Control(S_VQE_ENABLE, &on) < 0 && !alive);
  fail_init = false;
  CHECK(!ai.Control(S_VQE_ENABLE, &on));
  fail_process = true;
  CHECK(!ai.Read(pcm, out, 127));
  fail_process = false;
  CHECK(ai.Read(pcm, out, 127) == 127);
  std::thread reader([&] {
    for (int i = 0; i < 1000; ++i)
      CHECK(ai.Read(pcm, out, 127) == 127);
  });
  for (int i = 0; i < 100; ++i) {
    CHECK(!ai.Control(S_VQE_ENABLE, &off));
    CHECK(!ai.Control(S_VQE_ENABLE, &on));
  }
  reader.join();
}

static void TalkAndPlayback() {
  Params params = {{KEY_VQE_ENABLE, "1"},
                   {KEY_VQE_MODE, "0"},
                   {KEY_VQE_PARAM_FILE_PATH, "config.bin"},
                   {KEY_VQE_FRAME_SAMPLE, "256"}};
  for (auto order : {AI_LAYOUT_MIC_REF, AI_LAYOUT_REF_MIC}) {
    Pcm pcm;
    AudioVqe talk(true);
    CHECK(talk.Configure(stereo, order, params));
    short out[1024];
    CHECK(talk.Read(pcm, out, 512) == 512);
    for (int i = 0; i < 512; ++i) {
      CHECK(out[2 * i] == (order == AI_LAYOUT_MIC_REF ? i - 6000 : 6000 - i));
      CHECK(out[2 * i] == out[2 * i + 1]);
    }
  }
  params[KEY_VQE_MODE] = "2";
  AudioVqe play(false);
  Pcm pcm;
  CHECK(play.Configure(stereo, AI_LAYOUT_NORMAL, params));
  std::vector<short> input(16384);
  for (size_t i = 0; i < input.size(); ++i)
    input[i] = i;
  const auto original = input;
  CHECK(play.Write(pcm, input.data(), 3) && pcm.sent.empty());
  CHECK(play.Write(pcm, input.data() + 6, 8189));
  CHECK(pcm.sent.size() == input.size() && original == input);
  for (int i = 0; i < 8192; ++i)
    CHECK(pcm.sent[2 * i] == 2 * i - 1 &&
          pcm.sent[2 * i + 1] == pcm.sent[2 * i]);
}

static void InvalidParameters() {
  for (auto bad : {"-1", "abc", "200", "9999999999999"}) {
    auto params = record;
    params[KEY_VQE_FRAME_SAMPLE] = bad;
    CHECK(!AudioVqe(true).Configure(mono, AI_LAYOUT_NORMAL, params));
  }
  auto params = record;
  params[KEY_ANR_NOISE_FACTOR] = "0.98bad";
  CHECK(!AudioVqe(true).Configure(mono, AI_LAYOUT_NORMAL, params));
  CHECK(!AudioVqe(false).Configure(mono, AI_LAYOUT_NORMAL, record));
  params[KEY_VQE_MODE] = "2";
  params[KEY_VQE_PARAM_FILE_PATH] = std::string(MAX_FILE_PATH_LEN, 'a');
  params[KEY_VQE_FRAME_SAMPLE] = "256";
  CHECK(!AudioVqe(false).Configure(mono, AI_LAYOUT_NORMAL, params));
}

#ifdef TEST_AUDIO_FILTERS
static void Filters() {
  CHECK(REFLECTOR(Filter)::IsMatch("AEC", KEY_INPUTDATATYPE "=" AUDIO_PCM_S16 "\n"));
  const std::string base =
      "sample_rate=16000\nframe_num=256\npath=config.bin\n";
  CHECK(!REFLECTOR(Filter)::Create<Filter>("AEC", "sample_rate=0\n"));
  CHECK(!REFLECTOR(Filter)::Create<Filter>("ANR", "channel_num=1\n"));
  for (auto fmt : {AUDIO_PCM_S16, AUDIO_PCM_S16P}) {
    std::string params = base + "channel_num=2\nsample_format=" + fmt + "\n";
    auto aec = REFLECTOR(Filter)::Create<Filter>("AEC", params.c_str());
    CHECK(aec && !REFLECTOR(Filter)::Create<Filter>("ANR", params.c_str()));
    auto input = MediaBuffer::Alloc(1024);
    auto output = std::make_shared<MediaBuffer>();
    CHECK(input && aec->Process(input, output) < 0);
    input->SetValidSize(1024);
    input->SetUSTimeStamp(42);
    auto data = static_cast<short *>(input->GetPtr());
    bool planar = !strcmp(fmt, AUDIO_PCM_S16P);
    for (int i = 0; i < 256; ++i) {
      data[planar ? i : 2 * i] = i;
      data[planar ? 256 + i : 2 * i + 1] = 5;
    }
    CHECK(!aec->Process(input, output) && output->GetValidSize() == 512);
    CHECK(output->GetUSTimeStamp() == 42);
    for (int i = 0; i < 256; ++i)
      CHECK(static_cast<short *>(output->GetPtr())[i] == i - 5);
  }
  const auto params = base + "channel_num=1\nsample_format=" AUDIO_PCM_S16 "\n";
  auto anr = REFLECTOR(Filter)::Create<Filter>("ANR", params.c_str());
  CHECK(anr);
  auto input = MediaBuffer::Alloc(512);
  auto output = std::make_shared<MediaBuffer>();
  CHECK(input);
  memset(input->GetPtr(), 0, 512);
  input->SetValidSize(512);
  CHECK(!anr->Process(input, output));
  CHECK(static_cast<short *>(output->GetPtr())[0] == 1);
  int enabled = 0;
  CHECK(!anr->IoCtrl(S_ANR_ON, &enabled));
  enabled = 1;
  CHECK(!anr->IoCtrl(G_ANR_ON, &enabled) && !enabled);
  CHECK(!anr->Process(input, output));
  CHECK(!memcmp(input->GetPtr(), output->GetPtr(), 512));
  fail_init = true;
  CHECK(!REFLECTOR(Filter)::Create<Filter>("ANR", params.c_str()));
  fail_init = false;
}
#endif

int main() {
#ifdef TEST_AUDIO_FILTERS
  Filters();
  CHECK(!alive);
#endif
  InvalidParameters();
  Capture();
  CHECK(!alive);
  TalkAndPlayback();
  CHECK(!alive);
}
