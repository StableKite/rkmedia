#include "buffer.h"
#include "check.h"
#include "flow.h"
#include "media_config.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

using namespace easymedia;
using Buffer = std::shared_ptr<MediaBuffer>;

struct Output {
  std::mutex lock;
  std::condition_variable changed;
  std::vector<Buffer> items;

  static void Receive(void *handler, Buffer mb) {
    auto &out = *static_cast<Output *>(handler);
    std::lock_guard<std::mutex> guard(out.lock);
    out.items.push_back(mb);
    out.changed.notify_all();
  }

  Buffer Wait(size_t count) {
    std::unique_lock<std::mutex> guard(lock);
    CHECK(changed.wait_for(guard, std::chrono::seconds(5),
                           [&] { return items.size() >= count; }));
    return items.at(count - 1);
  }
};

static std::shared_ptr<Flow> Create(const char *name,
                                    const std::string &params) {
  return REFLECTOR(Flow)::Create<Flow>(name, params.c_str());
}

static Buffer PCM(SampleInfo info, int64_t ts, bool last) {
  auto size = GetSampleSize(info) * info.nb_samples;
  auto mb =
      std::make_shared<SampleBuffer>(MediaBuffer::Alloc2(size + 16), info);
  CHECK(mb->GetPtr());
  memset(mb->GetPtr(), 0, size);
  memset(static_cast<uint8_t *>(mb->GetPtr()) + size, 0x7f, 16);
  mb->SetSamples(info.nb_samples);
  mb->SetUSTimeStamp(ts);
  mb->SetEOF(last);
  return mb;
}

static void G711() {
  const std::string outer = "name=ffmpeg_aud\ninput_data_type=audio:pcm_s16\n"
                            "output_data_type=audio:g711a\n";
  CHECK(!Create("audio_enc", outer));
  CHECK(!Create("audio_dec", "name=ffmpeg_aud\n"));
  MediaConfig cfg = {};
  cfg.type = Type::Audio;
  cfg.aud_cfg.sample_info = {SAMPLE_FMT_S16, 1, 8000, 160};
  cfg.aud_cfg.bit_rate = 64000;
  auto params = JoinFlowParam(outer, 1, to_param_string(cfg, AUDIO_G711A));
  auto bad = params;
  bad.replace(bad.find("bitrate=64000"), 13, "bitrate=oops");
  CHECK(!Create("audio_enc", bad));
  Output encoded, decoded;
  auto enc = Create("audio_enc", params);
  auto dec =
      Create("audio_dec", "name=ffmpeg_aud\n input_data_type=audio:g711a\n"
                          "channel_num=1\nsample_rate=8000\nframe_num=160\n");
  CHECK(enc && dec);
  enc->SetOutputCallBack(&encoded, Output::Receive);
  dec->SetOutputCallBack(&decoded, Output::Receive);
  for (size_t i = 0; i < 12; ++i) {
    auto mb = PCM(cfg.aud_cfg.sample_info, 1234567 + i * 20000, i == 11);
    enc->SendInput(mb, 0);
    auto packet = encoded.Wait(i + 1);
    CHECK(packet && packet->GetValidSize() == 160);
    CHECK(packet->GetUSTimeStamp() == mb->GetUSTimeStamp());
    auto ptr = packet->GetPtr();
    dec->SendInput(packet, 0);
    auto pcm = decoded.Wait(i + 1);
    CHECK(pcm && pcm->GetValidSize() == 320);
    CHECK(pcm->GetUSTimeStamp() == mb->GetUSTimeStamp());
    CHECK(packet->GetPtr() == ptr && packet->GetValidSize() == 160);
  }
  auto end = std::make_shared<MediaBuffer>();
  end->SetEOF(true);
  dec->SendInput(end, 0);
}

static void AAC() {
  Output encoded;
  const std::string outer = "name=ffmpeg_aud\ninput_data_type=audio:pcm_fltp\n"
                            "output_data_type=audio:aac\n";
  MediaConfig cfg = {};
  cfg.type = Type::Audio;
  cfg.aud_cfg.sample_info = {SAMPLE_FMT_FLTP, 2, 48000, 1024};
  cfg.aud_cfg.bit_rate = 96000;
  auto enc = Create("audio_enc",
                    JoinFlowParam(outer, 1, to_param_string(cfg, AUDIO_AAC)));
  CHECK(enc);
  enc->SetOutputCallBack(&encoded, Output::Receive);
  auto first = PCM({SAMPLE_FMT_S16, 2, 48000, 1024}, 1000000, false);
  auto second = PCM(cfg.aud_cfg.sample_info, 1021333, false);
  auto last = PCM({SAMPLE_FMT_S16, 2, 48000, 256}, 1042667, true);
  enc->SendInput(first, 0);
  enc->SendInput(second, 0);
  enc->SendInput(last, 0);
  auto packet = encoded.Wait(4);
  CHECK(packet && packet->GetUSTimeStamp() == 1042667);
  CHECK(last->GetValidSize() == 1024);
  CHECK(static_cast<uint8_t *>(last->GetPtr())[1024] == 0x7f);
}

int main() {
  G711();
  AAC();
}
