#include "buffer.h"
#include "check.h"
#include "decoder.h"
#include "encoder.h"
#include "filter.h"

using namespace easymedia;

static void TestAudioBuffers() {
  auto enc = REFLECTOR(Encoder)::Create<AudioEncoder>(
      "ffmpeg_aud", "output_data_type=audio:g711a\n");
  CHECK(enc);
  CHECK(enc->SendInput(nullptr) == -EINVAL);
  CHECK(!enc->FetchOutput() && errno == EINVAL);
  MediaConfig cfg = {};
  cfg.type = Type::Audio;
  cfg.aud_cfg.sample_info = {SAMPLE_FMT_S16, 1, 8000, 160};
  cfg.aud_cfg.codec_type = CODEC_TYPE_G711A;
  CHECK(enc->InitConfig(cfg));
  auto in = std::make_shared<SampleBuffer>(MediaBuffer::Alloc2(320),
                                           cfg.aud_cfg.sample_info);
  CHECK(in->GetPtr());
  memset(in->GetPtr(), 0, 320);
  in->SetSamples(160);
  in->SetUSTimeStamp(1234567890);
  auto bad = cfg;
  bad.aud_cfg.sample_info.channels = 0;
  CHECK(!enc->InitConfig(bad));
  in->SetChannels(2);
  CHECK(enc->SendInput(in) == -EINVAL);
  in->SetChannels(1);
  in->SetValidSize(319);
  CHECK(enc->SendInput(in) == -EINVAL);
  in->SetValidSize(322);
  CHECK(enc->SendInput(in) == -EINVAL);
  in->SetValidSize(320);
  in->GetSampleInfo().fmt = SAMPLE_FMT_FLTP;
  CHECK(enc->SendInput(in) == -EINVAL);
  in->GetSampleInfo().fmt = SAMPLE_FMT_S16;
  CHECK(!enc->SendInput(in));
  auto first = enc->FetchOutput();
  CHECK(first && first->GetValidSize() == 160);
  CHECK(first->GetUSTimeStamp() == in->GetUSTimeStamp());
  CHECK(enc->InitConfig(cfg));
  auto raw = MediaBuffer::Alloc(320);
  CHECK(raw);
  memset(raw->GetPtr(), 0, 320);
  raw->SetType(Type::Audio);
  raw->SetValidSize(320);
  raw->SetUSTimeStamp(42);
  CHECK(!enc->SendInput(raw));
  auto second = enc->FetchOutput();
  CHECK(second && second->GetUSTimeStamp() == 42);
  CHECK(second->GetValidSize() == first->GetValidSize());
  CHECK(!memcmp(first->GetPtr(), second->GetPtr(), 160));

  auto dec = REFLECTOR(Decoder)::Create<AudioDecoder>(
      "ffmpeg_aud", "input_data_type=audio:g711a\n");
  CHECK(dec && dec->InitConfig(cfg));
  CHECK(!dec->SendInput(first));
  auto pcm = dec->FetchOutput();
  CHECK(pcm && pcm->GetUSTimeStamp() == in->GetUSTimeStamp());
  CHECK(pcm->GetValidSize() == 320 && pcm->GetSampleFormat() == SAMPLE_FMT_S16);
  CHECK(!dec->InitConfig(bad));
  second->SetValidSize(161);
  CHECK(dec->SendInput(second) == -EINVAL);
  second->SetValidSize(160);
  CHECK(!dec->SendInput(second));
  auto last = dec->FetchOutput();
  CHECK(last && last->GetUSTimeStamp() == 42);
  CHECK(dec->InitConfig(cfg));

  // Fill the decoder queue. A retry must still refer to the original input.
  int sent = 0, received = 0, retries = 0;
  while (sent < 12) {
    auto packet = MediaBuffer::Alloc(160);
    CHECK(packet);
    memset(packet->GetPtr(), 0xd5, 160);
    packet->SetType(Type::Audio);
    packet->SetValidSize(160);
    packet->SetUSTimeStamp(2000000 + sent * 20000);
    int ret = dec->SendInput(packet);
    if (ret == -EAGAIN) {
      CHECK(packet->GetValidSize() == 160);
      ++retries;
      while (auto out = dec->FetchOutput()) {
        CHECK(!out->IsEOF() &&
              out->GetUSTimeStamp() == 2000000 + received * 20000);
        ++received;
      }
      ret = dec->SendInput(packet);
    }
    CHECK(!ret && !packet->GetValidSize());
    ++sent;
  }
  while (auto out = dec->FetchOutput()) {
    CHECK(out->GetUSTimeStamp() == 2000000 + received * 20000);
    ++received;
  }
  CHECK(retries > 0 && sent == received);
  CHECK(!dec->SendInput(nullptr));
  auto end = dec->FetchOutput();
  CHECK(end && end->IsEOF());
}

static void TestAAC() {
  auto encoder = REFLECTOR(Encoder)::Create<AudioEncoder>(
      "ffmpeg_aud", "output_data_type=audio:aac\n");
  auto decoder = REFLECTOR(Decoder)::Create<AudioDecoder>(
      "ffmpeg_aud", "input_data_type=audio:aac\n");
  CHECK(encoder && decoder);
  MediaConfig cfg = {};
  cfg.type = Type::Audio;
  cfg.aud_cfg.sample_info = {SAMPLE_FMT_S16, 2, 48000, 1024};
  cfg.aud_cfg.codec_type = CODEC_TYPE_AAC;
  cfg.aud_cfg.bit_rate = 96000;
  CHECK(encoder->InitConfig(cfg) && decoder->InitConfig(cfg));
  auto in = std::make_shared<SampleBuffer>(MediaBuffer::Alloc2(4096),
                                           cfg.aud_cfg.sample_info);
  memset(in->GetPtr(), 0, in->GetSize());
  in->SetSamples(1024);
  int decoded = 0;
  const int64_t start = 1234567890;
  for (int i = 0; i < 6; ++i) {
    in->SetUSTimeStamp(start + i * 1024000LL / 48);
    if (i == 4)
      in->SetSamples(256);
    CHECK(encoder->SendInput(i == 5 ? nullptr : in) == 0);
    while (auto packet = encoder->FetchOutput()) {
      if (packet->IsEOF())
        break;
      // AAC has one 1024-sample priming packet. The public time unit is us.
      auto expected = start + (decoded - 1) * 1024000LL / 48;
      CHECK(llabs(packet->GetUSTimeStamp() - expected) <= 1);
      // ADTS, AAC-LC, 48 kHz stereo. Alternate exact and padded buffers.
      size_t size = packet->GetValidSize() + 7;
      CHECK(size > 7 && size < 8192);
      size_t padding = decoded % 2 ? 64 : 0;
      auto adts = MediaBuffer::Alloc(size + padding);
      auto *data = static_cast<unsigned char *>(adts->GetPtr());
      data[0] = 0xff;
      data[1] = 0xf1;
      data[2] = 0x4c;
      data[3] = 0x80 | (size >> 11);
      data[4] = size >> 3;
      data[5] = ((size & 7) << 5) | 31;
      data[6] = 0xfc;
      memcpy(data + 7, packet->GetPtr(), size - 7);
      memset(data + size, 0, padding);
      adts->SetValidSize(size);
      adts->SetType(Type::Audio);
      adts->SetUSTimeStamp(packet->GetUSTimeStamp());
      if (decoded == 0) {
        auto split = REFLECTOR(Decoder)::Create<AudioDecoder>(
            "ffmpeg_aud", "input_data_type=audio:aac\n");
        CHECK(split && split->InitConfig(cfg));
        auto prefix = std::make_shared<MediaBuffer>(data, 4);
        prefix->SetValidSize(4);
        prefix->SetType(Type::Audio);
        prefix->SetUSTimeStamp(987654321);
        CHECK(!split->SendInput(prefix) && !prefix->IsValid());
        CHECK(!split->FetchOutput());
        auto joined = MediaBuffer::Alloc(size * 2 - 4);
        CHECK(joined);
        auto ptr = static_cast<uint8_t *>(joined->GetPtr());
        memcpy(ptr, data + 4, size - 4);
        memcpy(ptr + size - 4, data, size);
        joined->SetType(Type::Audio);
        joined->SetValidSize(size * 2 - 4);
        joined->SetUSTimeStamp(987675654);
        CHECK(!split->SendInput(joined));
        CHECK(joined->GetPtr() == ptr + size - 4);
        CHECK(joined->GetValidSize() == size && joined->GetSize() == size);
        auto block = split->FetchOutput();
        CHECK(block && block->GetUSTimeStamp() == 987654321);
        CHECK(!split->SendInput(joined) && !joined->IsValid());
        block = split->FetchOutput();
        CHECK(block && block->GetValidSize() == 4096);
      }
      CHECK(!decoder->SendInput(adts));
      auto pcm = decoder->FetchOutput();
      CHECK(pcm && pcm->GetValidSize() == 4096);
      CHECK(pcm->GetSize() == pcm->GetValidSize());
      CHECK(pcm->GetUSTimeStamp() == packet->GetUSTimeStamp());
      CHECK(pcm->GetSampleFormat() == SAMPLE_FMT_S16);
      ++decoded;
    }
  }
  CHECK(decoded == 6);
  CHECK(!decoder->SendInput(nullptr));
}

static void TestVideo() {
  auto enc = REFLECTOR(Encoder)::Create<VideoEncoder>(
      "ffmpeg_vid", "output_data_type=video:h264\nname=libx264\n");
  if (!enc) {
    fprintf(stderr, "libx264 unavailable, skipping software H.264\n");
    return;
  }
  auto dec = REFLECTOR(Decoder)::Create<VideoDecoder>(
      "ffmpeg_vid", "input_data_type=video:h264\nsplit_mode=0\n");
  CHECK(dec);
  MediaConfig cfg = {};
  cfg.type = Type::Video;
  auto &v = cfg.vid_cfg;
  v.image_cfg.image_info = {PIX_FMT_NV12, 128, 64, 144, 80};
  v.image_cfg.codec_type = CODEC_TYPE_H264;
  v.bit_rate = 300000;
  v.frame_rate = 25;
  v.frame_rate_den = 1;
  v.gop_size = 12;
  v.qp_max = 51;
  v.qp_step = 4;
  v.profile = 100;
  v.level = 31;
  CHECK(enc->InitConfig(cfg));
  auto in = MediaBuffer::Alloc(CalPixFmtSize(v.image_cfg.image_info));
  in->SetValidSize(16);
  CHECK(enc->SendInput(in) < 0);
  in->SetValidSize(in->GetSize());
  int frames = 0;
  auto drain = [&] {
    while (auto image = dec->FetchOutput()) {
      CHECK(image->GetValidSize() == 128 * 64 * 3 / 2);
      auto *data = static_cast<unsigned char *>(image->GetPtr());
      CHECK(abs(data[0] - (40 + 10 * frames)) < 5);
      ++frames;
    }
  };
  for (int i = 0; i <= 8; ++i) {
    memset(in->GetPtr(), 128, in->GetSize());
    memset(in->GetPtr(), 40 + 10 * i, 144 * 80);
    in->SetUSTimeStamp(i);
    CHECK(!enc->SendInput(i == 8 ? nullptr : in));
    while (auto packet = enc->FetchOutput()) {
      if (packet->IsEOF())
        break;
      CHECK(!dec->SendInput(packet));
      drain();
    }
  }
  CHECK(!dec->SendInput(nullptr));
  drain();
  CHECK(frames == 8);
}

int main() {
  TestAudioBuffers();
  TestVideo();
  TestAAC();
  const char *params =
      "sample_format=audio:pcm_s16\nchannel_num=1\nsample_rate=16000\n";
  auto resample = REFLECTOR(Filter)::Create<Filter>("ffmpeg_resample", params);
  CHECK(resample);
  SampleInfo info = {SAMPLE_FMT_S16, 2, 48000, 480};
  auto in = std::make_shared<SampleBuffer>(MediaBuffer::Alloc2(1920), info);
  CHECK(in->GetPtr());
  memset(in->GetPtr(), 0, in->GetSize());
  in->SetValidSize(1920);
  auto out = std::make_shared<MediaBuffer>();
  for (int i = 0; i < 5; ++i) {
    in->SetUSTimeStamp(i * 10000);
    CHECK(resample->Process(in, out) == 0);
    CHECK(out && out->GetValidSize() > 0 && out->GetValidSize() <= 320);
    if (i)
      CHECK(out->GetValidSize() == 320);
    for (size_t j = 0; j < out->GetValidSize(); ++j)
      CHECK(static_cast<unsigned char *>(out->GetPtr())[j] == 0);
  }
  auto fifo = REFLECTOR(Filter)::Create<Filter>(
      "ffmpeg_audio_fifo", "sample_format=audio:pcm_s16\nchannel_num=2\n"
                           "sample_rate=48000\nframe_num=960\n");
  CHECK(fifo);
  CHECK(!fifo->SendInput(in));
  CHECK(!fifo->FetchOutput());
  in->SetChannels(1);
  CHECK(fifo->SendInput(in) < 0);
  in->SetChannels(2);
  CHECK(!fifo->SendInput(in));
  auto chunk = fifo->FetchOutput();
  CHECK(chunk && chunk->GetValidSize() == 3840);
  CHECK(!fifo->FetchOutput());
  in->SetValidSize(1);
  CHECK(fifo->SendInput(in) < 0);
  CHECK(resample->Process(in, out) < 0);
}
