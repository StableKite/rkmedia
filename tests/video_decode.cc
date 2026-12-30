#include "buffer.h"
#include "check.h"
#include "decoder.h"
#include "encoder.h"
#include "flow.h"
#include "key_string.h"

#include <cerrno>
#include <cmath>
#include <cstring>

using namespace easymedia;
using Buffer = std::shared_ptr<MediaBuffer>;

static std::vector<Buffer> Encode() {
  auto enc = REFLECTOR(Encoder)::Create<VideoEncoder>(
      "ffmpeg_vid", "output_data_type=video:h264\nname=libx264\n");
  if (!enc)
    return {};
  MediaConfig cfg = {};
  cfg.type = Type::Video;
  auto &v = cfg.vid_cfg;
  v.image_cfg.image_info = {PIX_FMT_NV12, 128, 64, 128, 64};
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
  auto frame = MediaBuffer::Alloc(128 * 64 * 3 / 2);
  CHECK(frame && frame->GetPtr());
  frame->SetValidSize(frame->GetSize());
  memset(frame->GetPtr(), 128, frame->GetSize());
  std::vector<Buffer> packets;
  for (int i = 0; i <= 12; ++i) {
    memset(frame->GetPtr(), 32 + 12 * i, 128 * 64);
    frame->SetUSTimeStamp(40000LL * (i + 1));
    CHECK(!enc->SendInput(i == 12 ? nullptr : frame));
    while (auto pkt = enc->FetchOutput()) {
      if (pkt->IsEOF())
        break;
      CHECK(pkt->GetPtr() && pkt->IsValid());
      packets.push_back(pkt);
    }
  }
  CHECK(packets.size() == 12);
  return packets;
}

struct Images {
  int count = 0;
  bool timestamps = false;
  static void Receive(void *arg, Buffer image) {
    auto &self = *static_cast<Images *>(arg);
    CHECK(image && image->GetType() == Type::Image);
    CHECK(image->GetValidSize() == 128 * 64 * 3 / 2);
    auto bytes = static_cast<uint8_t *>(image->GetPtr());
    CHECK(bytes && std::abs(bytes[0] - (32 + 12 * self.count)) < 5);
    ++self.count;
    if (self.timestamps)
      CHECK(image->GetUSTimeStamp() == 40000LL * self.count);
  }
};

static std::vector<uint8_t> Join(const std::vector<Buffer> &packets) {
  std::vector<uint8_t> bytes;
  for (const auto &pkt : packets) {
    auto p = static_cast<uint8_t *>(pkt->GetPtr());
    bytes.insert(bytes.end(), p, p + pkt->GetValidSize());
  }
  return bytes;
}

static void Split(const std::vector<uint8_t> &stream, size_t step, bool eof) {
  auto dec = REFLECTOR(Decoder)::Create<VideoDecoder>(
      "ffmpeg_vid", "input_data_type=video:h264\nsplit_mode=1\n");
  CHECK(dec);
  Images frames;
  auto receive = [&] {
    int before = frames.count;
    while (auto image = dec->FetchOutput())
      Images::Receive(&frames, image);
    return frames.count > before;
  };
  int retries = 0;
  auto send = [&](Buffer buf) {
    int ret;
    while ((ret = dec->SendInput(buf)) == -EAGAIN) {
      CHECK(++retries <= 12);
      CHECK(receive());
    }
    CHECK(ret == 0);
    receive();
  };
  for (size_t pos = 0; pos < stream.size(); pos += step) {
    size_t n = std::min(step, stream.size() - pos);
    auto buf = MediaBuffer::Alloc(n);
    auto ptr = buf->GetPtr();
    CHECK(ptr);
    memcpy(ptr, stream.data() + pos, n);
    buf->SetValidSize(n);
    buf->SetEOF(eof && pos + n == stream.size());
    send(buf);
    CHECK(buf->GetPtr() == ptr && buf->GetValidSize() == n);
    CHECK(buf->GetSize() == n && !memcmp(ptr, stream.data() + pos, n));
  }
  if (!eof)
    send(nullptr);
  CHECK(frames.count == 12);
  if (step == stream.size())
    CHECK(retries > 0);
}

class Sink : public Flow {
public:
  Images frames;
  Sink() {
    SlotMap slots;
    slots.thread_model = Model::SYNC;
    slots.input_slots.push_back(0);
    slots.process = [](Flow *sink, MediaBufferVector &buffers) {
      if (!buffers.empty() && buffers[0])
        Images::Receive(&static_cast<Sink *>(sink)->frames, buffers[0]);
      return true;
    };
    CHECK(InstallSlotMap(slots, "decode-sink", -1));
  }
  ~Sink() override { StopAllThread(); }
};

static void FlowDecode(const std::vector<Buffer> &packets, bool split) {
  std::string outer;
  PARAM_STRING_APPEND(outer, KEY_NAME, "ffmpeg_vid");
  PARAM_STRING_APPEND(outer, KEK_THREAD_SYNC_MODEL, KEY_SYNC);
  std::string args = "input_data_type=video:h264\n";
  PARAM_STRING_APPEND_TO(args, KEY_MPP_SPLIT_MODE, split ? 1 : 0);
  PARAM_STRING_APPEND_TO(args, KEY_OUTPUT_TIMEOUT, -1);
  auto params = JoinFlowParam(outer, 1, args);
  Images frames;
  frames.timestamps = !split;
  auto flow = REFLECTOR(Flow)::Create<Flow>("video_dec", params.c_str());
  CHECK(flow);
  auto sink = std::make_shared<Sink>();
  CHECK(flow->AddDownFlow(sink, 0, 0));
  flow->SetOutputCallBack(&frames, Images::Receive);
  if (split) {
    auto bytes = Join(packets);
    auto buf = std::make_shared<MediaBuffer>(bytes.data(), bytes.size());
    buf->SetValidSize(bytes.size());
    flow->SendInput(buf, 0);
    CHECK(buf->GetPtr() == bytes.data() && buf->GetValidSize() == bytes.size());
  } else {
    for (auto packet : packets)
      flow->SendInput(packet, 0);
  }
  auto end = std::make_shared<MediaBuffer>();
  end->SetEOF(true);
  flow->SendInput(end, 0);
  CHECK(frames.count == 12);
  CHECK(sink->frames.count == frames.count);
  flow->RemoveDownFlow(sink);
  CHECK(!REFLECTOR(Flow)::Create<Flow>("video_dec", outer.c_str()));
}

int main() {
  auto packets = Encode();
  if (packets.empty())
    return 77;
  FlowDecode(packets, false);
  FlowDecode(packets, true);
  auto bytes = Join(packets);
  Split(bytes, bytes.size(), false);
  Split(bytes, 17, true);
  Split(bytes, 1, false);
  CHECK(!REFLECTOR(Decoder)::Create<VideoDecoder>(
      "ffmpeg_vid", "input_data_type=video:h264\nsplit_mode=bad\n"));
}
