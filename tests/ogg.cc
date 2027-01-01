#include "buffer.h"
#include "check.h"
#include "demuxer.h"
#include "encoder.h"
#include "muxer.h"
#ifdef TEST_OGG_FLOW
#include "flow.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

using namespace easymedia;
using Buffer = std::shared_ptr<MediaBuffer>;

class MemoryStream : public Stream {
public:
  std::vector<uint8_t> bytes;
  bool short_write = false;
  bool read_error = false;

  explicit MemoryStream(bool allow_seek = true) {
    SetReadable(true);
    SetWriteable(true);
    SetSeekable(allow_seek);
  }
  int Open() override { return 0; }
  int Close() override { return 0; }
  size_t Read(void *p, size_t size, size_t count) override {
    if (read_error)
      return SIZE_MAX;
    count = std::min(count, (bytes.size() - pos) / size);
    if (count)
      memcpy(p, bytes.data() + pos, count * size);
    pos += count * size;
    return count;
  }
  size_t Write(const void *p, size_t size, size_t count) override {
    auto begin = static_cast<const uint8_t *>(p);
    if (short_write && count)
      --count;
    bytes.insert(bytes.end(), begin, begin + size * count);
    return count;
  }
  static int Callback(void *ctx, uint8_t *p, int len) {
    return static_cast<MemoryStream *>(ctx)->Write(p, 1, len);
  }
  long Tell() override { return pos; }
  int Seek(int64_t offset, int mode) override {
    CHECK(Seekable());
    int64_t base = mode == SEEK_CUR ? pos : mode == SEEK_END ? bytes.size() : 0;
    if (offset < -base || offset > static_cast<int64_t>(bytes.size()) - base)
      return -1;
    pos = base + offset;
    return 0;
  }
  bool Eof() override { return pos == bytes.size(); }

private:
  size_t pos = 0;
};

static MediaConfig Config(int channels, int rate) {
  MediaConfig cfg = {};
  cfg.type = Type::Audio;
  cfg.aud_cfg.sample_info = {SAMPLE_FMT_S16, channels, rate, 1024};
  cfg.aud_cfg.quality = 0.6f;
  cfg.aud_cfg.codec_type = CODEC_TYPE_VORBIS;
  return cfg;
}

static int Sample(int frame, int ch) {
  return 12000 * std::sin((ch + 1) * 0.08 * frame);
}

static const int64_t start = -1234567;
static std::shared_ptr<SampleBuffer> PCM(const MediaConfig &cfg, int pos,
                                         int count, bool last) {
  auto info = cfg.aud_cfg.sample_info;
  auto size = GetSampleSize(info) * count;
  auto frame = std::make_shared<SampleBuffer>(MediaBuffer::Alloc2(size), info);
  CHECK(frame->GetPtr());
  auto ptr = static_cast<uint8_t *>(frame->GetPtr());
  for (int i = 0; i < count; ++i)
    for (int ch = 0; ch < info.channels; ++ch) {
      uint16_t s = Sample(pos + i, ch);
      *ptr++ = s & 255;
      *ptr++ = s >> 8;
    }
  frame->SetSamples(count);
  frame->SetUSTimeStamp(start + pos * 1000000LL / info.sample_rate);
  frame->SetEOF(last);
  return frame;
}

static auto EncoderInstance() -> std::shared_ptr<AudioEncoder> {
  auto enc = REFLECTOR(Encoder)::Create<AudioEncoder>("libvorbisenc");
  CHECK(enc);
  return enc;
}

static auto Mux() -> std::shared_ptr<Muxer> {
  auto mux = REFLECTOR(Muxer)::Create<Muxer>("liboggmuxer");
  CHECK(mux && !mux->IncludeEncoder());
  return mux;
}

static auto Demux() -> std::shared_ptr<Demuxer> {
  auto demux = REFLECTOR(Demuxer)::Create<Demuxer>("oggvorbis");
  CHECK(demux && demux->IncludeDecoder());
  return demux;
}

static void Invalid() {
  auto enc = EncoderInstance();
  CHECK(enc->SendInput(nullptr) < 0 && !enc->FetchOutput());
  CHECK(!enc->InitConfig(Config(0, 48000)));
  CHECK(!enc->InitConfig(Config(1, 0)));
  auto cfg = Config(2, 48000);
  cfg.aud_cfg.quality = std::numeric_limits<float>::quiet_NaN();
  CHECK(!enc->InitConfig(cfg));
  cfg = Config(2, 48000);
  CHECK(enc->InitConfig(cfg));
  CHECK(!enc->InitConfig(cfg));
  auto frame = PCM(cfg, 0, 100, false);
  CHECK(enc->SendInput(PCM(Config(1, 48000), 0, 100, false)) < 0);
  CHECK(enc->SendInput(PCM(Config(2, 44100), 0, 100, false)) < 0);
  frame->SetValidSize(frame->GetSize() - 1);
  CHECK(enc->SendInput(frame) < 0);
  // SetSamples normalizes out-of-range values to an empty frame. Exercise
  // inconsistent metadata as supplied by a caller through GetSampleInfo.
  frame->SetSamples(100);
  frame->GetSampleInfo().nb_samples = 101;
  CHECK(enc->SendInput(frame) < 0);
  frame->GetSampleInfo().nb_samples = -1;
  CHECK(enc->SendInput(frame) < 0);

  auto mux = Mux();
  int id = -1;
  CHECK(!mux->NewMuxerStream(cfg, nullptr, id) && id == -1);
  CHECK(!mux->NewMuxerStream(cfg, frame, id));
  auto extra = enc->GetExtraData();
  auto size = extra->GetValidSize();
  for (auto bad : {size_t(0), size_t(1), size / 2, size - 1, size + 1}) {
    extra->SetValidSize(bad);
    CHECK(!mux->NewMuxerStream(cfg, extra, id) && id == -1);
  }
  extra->SetValidSize(size);
  CHECK(!mux->NewMuxerStream(Config(1, 48000), extra, id));
  CHECK(mux->NewMuxerStream(cfg, extra, id));
  CHECK(!mux->WriteHeader(id + 1));
  CHECK(!mux->Write(nullptr, id));
  auto output = std::make_shared<MemoryStream>();
  output->short_write = true;
  CHECK(mux->SetIoStream(output));
  CHECK(!mux->WriteHeader(id) && errno == EIO);
  CHECK(!mux->WriteHeader(id) && errno == EINVAL);
  mux = Mux();
  CHECK(mux->NewMuxerStream(cfg, extra, id));
  CHECK(mux->SetWriteCallback(output.get(), MemoryStream::Callback));
  CHECK(!mux->WriteHeader(id) && errno == EIO);
  mux = Mux();
  CHECK(mux->NewMuxerStream(cfg, extra, id));
  CHECK(mux->WriteHeader(id));
  CHECK(!mux->WriteHeader(id));
  CHECK(!mux->Write(PCM(cfg, 0, 10, true), id));
  auto end = mux->Write(nullptr, id);
  CHECK(end && end->IsEOF());
  CHECK(!mux->Write(nullptr, id));
  CHECK(mux->NewMuxerStream(cfg, extra, id)); // abandon before writing

  auto demux = Demux();
  MediaConfig out = {};
  CHECK(!demux->Read() && !demux->GetComment());
  auto input = std::make_shared<MemoryStream>();
  CHECK(!demux->Init(nullptr, &out));
  CHECK(!demux->Init(input, nullptr));
  input->read_error = true;
  CHECK(!demux->Init(input, &out));
  input->read_error = false;
  input->bytes.assign(512, 0x7f);
  CHECK(!demux->Init(input, &out));
}

static void Decode(const std::vector<uint8_t> &encoded, int channels, int rate,
                   int frames, bool seekable) {
  auto input = std::make_shared<MemoryStream>(seekable);
  input->bytes = encoded;
  std::weak_ptr<Stream> observer = input;
  auto demux = Demux();
  MediaConfig out = {};
  CHECK(demux->Init(input, &out));
  CHECK(!demux->Init(input, &out));
  input.reset();
  CHECK(!observer.expired());
  CHECK(out.type == Type::Audio && out.aud_cfg.codec_type == CODEC_TYPE_VORBIS);
  CHECK(out.aud_cfg.sample_info.fmt == SAMPLE_FMT_S16);
  CHECK(out.aud_cfg.sample_info.sample_rate == rate);
  CHECK(out.aud_cfg.sample_info.channels == channels);
  CHECK(demux->GetComment() && *demux->GetComment());
  CHECK(strstr(*demux->GetComment(), "libvorbisenc"));
  if (seekable)
    CHECK(std::abs(demux->total_time * rate - frames) < 0.5);
  CHECK(!demux->Read(1));
  CHECK(!demux->Read(SIZE_MAX));
  double error = 0;
  double energy = 0;
  int pos = 0;
  for (;;) {
    auto packet = demux->Read(seekable ? 511 : 0);
    CHECK(packet);
    if (packet->IsEOF()) {
      CHECK(!packet->IsValid());
      break;
    }
    auto data = std::static_pointer_cast<SampleBuffer>(packet);
    CHECK(data->GetSampleFormat() == SAMPLE_FMT_S16);
    CHECK(data->GetSamples() > 0 && data->GetChannels() == channels);
    CHECK(data->GetValidSize() == data->GetSamples() * data->GetSampleSize());
    auto ptr = static_cast<uint8_t *>(data->GetPtr());
    for (int i = 0; i < data->GetSamples(); ++i, ++pos)
      for (int ch = 0; ch < channels; ++ch, ptr += 2) {
        int value = ptr[0] | (ptr[1] << 8);
        if (value >= 32768)
          value -= 65536;
        double expected = Sample(pos, ch);
        error += (value - expected) * (value - expected);
        energy += expected * expected;
      }
    CHECK(pos <= frames);
  }
  CHECK(pos == frames);
  CHECK(error < energy * 0.02);
  auto again = demux->Read();
  CHECK(again && again->IsEOF());
  demux.reset();
  CHECK(observer.expired());
}

static void RoundTrip(int channels, int rate, int frames, bool last_payload) {
  auto cfg = Config(channels, rate);
  auto enc = EncoderInstance();
  CHECK(enc->InitConfig(cfg));
  auto mux = Mux();
  auto output = std::make_shared<MemoryStream>();
  MemoryStream callback, returned;
  CHECK(mux->SetIoStream(output));
  CHECK(mux->SetWriteCallback(&callback, MemoryStream::Callback));
  auto extra = enc->GetExtraData();
  auto copy = MediaBuffer::Alloc(extra->GetValidSize());
  CHECK(copy);
  memcpy(copy->GetPtr(), extra->GetPtr(), extra->GetValidSize());
  copy->SetValidSize(extra->GetValidSize());
  copy->SetUserFlag(extra->GetUserFlag());
  int id;
  CHECK(mux->NewMuxerStream(cfg, copy, id));
  auto header = mux->WriteHeader(id);
  CHECK(header && header->GetValidSize() > 4);
  CHECK(!memcmp(header->GetPtr(), "OggS", 4));
  returned.Write(header->GetPtr(), 1, header->GetValidSize());
  int eos = 0;
  int64_t timestamp = start;
  auto drain = [&] {
    while (auto packet = enc->FetchOutput()) {
      CHECK(packet->IsValid() && !eos);
      CHECK(packet->GetUSTimeStamp() >= timestamp);
      timestamp = packet->GetUSTimeStamp();
      auto page = mux->Write(packet, id);
      if (page)
        returned.Write(page->GetPtr(), 1, page->GetValidSize());
      else
        CHECK(errno == EAGAIN);
      if (packet->IsEOF()) {
        CHECK(page && page->IsEOF());
        ++eos;
      }
    }
  };
  for (int pos = 0; pos < frames;) {
    int count = std::min(1024, frames - pos);
    auto pcm = PCM(cfg, pos, count, last_payload && pos + count == frames);
    CHECK(enc->SendInput(pcm) == 0);
    drain();
    pos += count;
  }
  CHECK((eos == 1) == last_payload);
  CHECK(enc->SendInput(nullptr) == 0);
  drain();
  CHECK(eos == 1 && timestamp == start + frames * 1000000LL / rate);
  CHECK(enc->SendInput(nullptr) == 0 && !enc->FetchOutput());
  CHECK(enc->SendInput(PCM(cfg, 0, 10, false)) < 0);
  CHECK(returned.bytes == output->bytes && returned.bytes == callback.bytes);
  Decode(returned.bytes, channels, rate, frames, true);
  Decode(returned.bytes, channels, rate, frames, false);
}

#ifdef TEST_OGG_FLOW
static void FlowEnd() {
  struct Output {
    std::mutex mutex;
    std::condition_variable changed;
    Buffer last;
  } output;
  auto cfg = Config(2, 48000);
  auto params = JoinFlowParam("name=libvorbisenc\ninput_data_type=audio:pcm_s16\n"
                              "output_data_type=audio:vorbis\n",
                              1, to_param_string(cfg, AUDIO_VORBIS));
  auto flow = REFLECTOR(Flow)::Create<Flow>("audio_enc", params.c_str());
  CHECK(flow);
  flow->SetOutputCallBack(&output, [](void *ctx, Buffer data) {
    auto &out = *static_cast<Output *>(ctx);
    std::lock_guard<std::mutex> guard(out.mutex);
    out.last = data;
    out.changed.notify_all();
  });
  Buffer frame = PCM(cfg, 0, 2057, true);
  flow->SendInput(frame, 0);
  std::unique_lock<std::mutex> guard(output.mutex);
  CHECK(output.changed.wait_for(guard, std::chrono::seconds(5), [&] {
    return output.last && output.last->IsEOF();
  }));
  CHECK(output.last->IsValid());
  CHECK(output.last->GetUSTimeStamp() == start + 2057LL * 1000000 / 48000);
}
#endif

int main() {
  Invalid();
  RoundTrip(1, 44100, 5003, false);
  RoundTrip(2, 48000, 65536, true);
#ifdef TEST_OGG_FLOW
  FlowEnd();
#endif
}
