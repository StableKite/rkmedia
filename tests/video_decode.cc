#include "buffer.h"
#include "check.h"
#include "decoder.h"
#include "encoder.h"
#include "flow.h"
#include "key_string.h"
#include "rkmedia_api.h"
#include "video_encoder.h"
#include "video_packets.h"

#include <cerrno>
#include <climits>
#include <cmath>
#include <cstring>

using namespace easymedia;
using Buffer = std::shared_ptr<MediaBuffer>;

static std::vector<Buffer> Encode() {
  auto enc = REFLECTOR(Encoder)::Create<VideoEncoder>(
      "ffmpeg_vid", H264Parameters().c_str());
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

struct Expected {
  int width, height, y, u, v;
  void Check(const uint8_t *bytes, size_t size, bool nv12 = false) const {
    const size_t pixels = width * height;
    CHECK(bytes && size == pixels * 3 / 2);
    for (size_t i : {size_t(0), pixels / 2, pixels - 1})
      CHECK(std::abs(bytes[i] - y) < 5);
    for (size_t i : {size_t(0), pixels / 4 - 1}) {
      CHECK(std::abs(bytes[pixels + (nv12 ? 2 * i : i)] - u) < 5);
      CHECK(std::abs(bytes[pixels + (nv12 ? 2 * i + 1 : pixels / 4 + i)] - v) < 5);
    }
  }
};

struct Clip {
  const char *type;
  std::vector<Buffer> packets;
  std::vector<Expected> expected;
};

static Clip Alternating(const char *type) {
  Clip clip{type, {}, {}};
  bool hevc = !strcmp(type, VIDEO_H265);
  for (int i = 0; i < 12; ++i) {
    const bool big = i % 2;
    const auto *packet = hevc ? (big ? hevc_large : hevc_small)
                              : (big ? mjpeg_large : mjpeg_small);
    size_t n = hevc ? (big ? sizeof(hevc_large) : sizeof(hevc_small))
                    : (big ? sizeof(mjpeg_large) : sizeof(mjpeg_small));
    auto buf = MediaBuffer::Alloc(n);
    CHECK(buf && buf->GetPtr());
    memcpy(buf->GetPtr(), packet, n);
    buf->SetValidSize(n);
    buf->SetUSTimeStamp(40000LL * (i + 1));
    clip.packets.push_back(buf);
    clip.expected.push_back({big ? 128 : 96, big ? 80 : 48,
                             hevc ? (big ? 120 : 48) : (big ? 121 : 37),
                             hevc ? 80 : 73, hevc ? 165 : 170});
  }
  return clip;
}

struct Images {
  const Clip *clip;
  size_t count = 0;
  bool timestamps = false;
  bool nv12 = false;
  explicit Images(const Clip &source) : clip(&source) {}
  static void Receive(void *arg, Buffer image) {
    auto &self = *static_cast<Images *>(arg);
    CHECK(image && image->GetType() == Type::Image);
    CHECK(self.count < self.clip->expected.size());
    const auto &expected = self.clip->expected[self.count];
    auto &info = std::static_pointer_cast<ImageBuffer>(image)->GetImageInfo();
    CHECK(info.width == expected.width && info.vir_width == expected.width);
    CHECK(info.height == expected.height && info.vir_height == expected.height);
    CHECK(info.pix_fmt == (self.nv12 ? PIX_FMT_NV12 : PIX_FMT_YUV420P));
    image->BeginCPUAccess(true);
    expected.Check(static_cast<uint8_t *>(image->GetPtr()), image->GetValidSize(),
                   self.nv12);
    image->EndCPUAccess(true);
    ++self.count;
    if (self.timestamps)
      CHECK(image->GetUSTimeStamp() == 40000LL * int64_t(self.count));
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

static void Split(const Clip &clip, const std::vector<uint8_t> &stream,
                  size_t step, bool eof) {
  std::string args;
  PARAM_STRING_APPEND(args, KEY_INPUTDATATYPE, clip.type);
  PARAM_STRING_APPEND_TO(args, KEY_MPP_SPLIT_MODE, 1);
  auto dec = REFLECTOR(Decoder)::Create<VideoDecoder>(
      "ffmpeg_vid", args.c_str());
  CHECK(dec);
  CHECK(dec->Init());
  Images frames(clip);
  auto receive = [&] {
    size_t before = frames.count;
    while (auto image = dec->FetchOutput())
      Images::Receive(&frames, image);
    return frames.count > before;
  };
  size_t retries = 0;
  auto send = [&](Buffer buf) {
    int ret;
    while ((ret = dec->SendInput(buf)) == -EAGAIN) {
      CHECK(++retries <= clip.packets.size());
      CHECK(dec->SendInput(std::make_shared<MediaBuffer>()) == -EAGAIN);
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
  CHECK(frames.count == clip.expected.size());
  CHECK(!dec->SendInput(nullptr));
  CHECK(!dec->FetchOutput() && errno == 0);
  CHECK(dec->SendInput(clip.packets.front()) < 0);
  if (step == stream.size())
    CHECK(retries > 0);
}

class Sink : public Flow {
public:
  Images frames;
  explicit Sink(const Clip &clip) : frames(clip) {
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

static void FlowDecode(const Clip &clip, bool split) {
  std::string outer;
  PARAM_STRING_APPEND(outer, KEY_NAME, "ffmpeg_vid");
  PARAM_STRING_APPEND(outer, KEK_THREAD_SYNC_MODEL, KEY_SYNC);
  std::string args;
  PARAM_STRING_APPEND(args, KEY_INPUTDATATYPE, clip.type);
  PARAM_STRING_APPEND_TO(args, KEY_MPP_SPLIT_MODE, split ? 1 : 0);
  PARAM_STRING_APPEND_TO(args, KEY_OUTPUT_TIMEOUT, -1);
  auto params = JoinFlowParam(outer, 1, args);
  Images frames(clip);
  frames.timestamps = !split;
  auto flow = REFLECTOR(Flow)::Create<Flow>("video_dec", params.c_str());
  CHECK(flow);
  auto sink = std::make_shared<Sink>(clip);
  CHECK(flow->AddDownFlow(sink, 0, 0));
  flow->SetOutputCallBack(&frames, Images::Receive);
  if (split) {
    auto bytes = Join(clip.packets);
    auto buf = std::make_shared<MediaBuffer>(bytes.data(), bytes.size());
    buf->SetValidSize(bytes.size());
    flow->SendInput(buf, 0);
    CHECK(buf->GetPtr() == bytes.data() && buf->GetValidSize() == bytes.size());
  } else {
    for (auto packet : clip.packets)
      flow->SendInput(packet, 0);
  }
  auto end = std::make_shared<MediaBuffer>();
  end->SetEOF(true);
  flow->SendInput(end, 0);
  CHECK(frames.count == clip.expected.size());
  CHECK(sink->frames.count == frames.count);
  flow->RemoveDownFlow(sink);
  CHECK(!REFLECTOR(Flow)::Create<Flow>("video_dec", outer.c_str()));
}

static void FlowRoundTrip(const Clip &clip, bool synchronous, bool final_data,
                          const char *hevc = nullptr) {
  const std::string type = hevc ? VIDEO_H265 : VIDEO_H264;
  std::string outer = "name=ffmpeg_vid\ninput_cache_num=2\ninput_model=blocking\n";
  PARAM_STRING_APPEND(outer, KEY_INPUTDATATYPE, hevc ? IMAGE_YUV420P : IMAGE_NV12);
  PARAM_STRING_APPEND(outer, KEY_OUTPUTDATATYPE, type);
  if (synchronous)
    outer += "thread_model=sync\n";
  const int width = clip.expected.front().width;
  const int height = clip.expected.front().height;
  const size_t plane = (width + 16) * (height + 16);
  std::string params = "framerate=25/1\nframerate_in=25/1\n"
                       "bitrate=300000\ngop=12\nqp_max=51\nqp_step=4\n";
  PARAM_STRING_APPEND_TO(params, KEY_BUFFER_WIDTH, width);
  PARAM_STRING_APPEND_TO(params, KEY_BUFFER_HEIGHT, height);
  PARAM_STRING_APPEND_TO(params, KEY_BUFFER_VIR_WIDTH, width + 16);
  PARAM_STRING_APPEND_TO(params, KEY_BUFFER_VIR_HEIGHT, height + 16);
  if (hevc) {
    PARAM_STRING_APPEND(params, KEY_NAME, hevc);
  } else {
    params += H264Parameters() + "profile=100\nlevel=31\n";
  }
  const auto enc_params = JoinFlowParam(outer, 1, params);
  const auto dec_params = JoinFlowParam("name=ffmpeg_vid\nthread_model=sync\n",
                                        1, "input_data_type=" + type + "\nsplit_mode=0\n");
  auto encoder = FlowReflector::Create<Flow>("video_enc", enc_params.c_str());
  auto decoder = FlowReflector::Create<Flow>("video_dec", dec_params.c_str());
  CHECK(encoder && decoder && encoder->AddDownFlow(decoder, 0, 0));
  auto sink = std::make_shared<Sink>(clip);
  sink->frames.timestamps = true;
  CHECK(decoder->AddDownFlow(sink, 0, 0));
  std::vector<Buffer> encoded;
  encoder->SetOutputCallBack(&encoded, [](void *p, Buffer packet) {
    static_cast<std::vector<Buffer> *>(p)->push_back(packet);
  });
  for (size_t i = 0; i < clip.expected.size(); ++i) {
    auto frame = MediaBuffer::Alloc(plane * 3 / 2);
    CHECK(frame && frame->GetPtr());
    memset(frame->GetPtr(), 128, frame->GetSize());
    memset(frame->GetPtr(), clip.expected[i].y, plane);
    frame->SetValidSize(frame->GetSize());
    frame->SetUSTimeStamp(40000LL * (i + 1));
    frame->SetEOF(final_data && i + 1 == clip.expected.size());
    encoder->SendInput(frame, 0);
  }
  if (!final_data) {
    auto end = std::make_shared<MediaBuffer>();
    end->SetEOF(true);
    encoder->SendInput(end, 0);
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!encoder->IsAllBuffEmpty() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  CHECK(encoder->IsAllBuffEmpty());
  encoder->SetOutputCallBack(nullptr, nullptr);
  encoder->RemoveDownFlow(decoder);
  encoder.reset();
  CHECK(sink->frames.count == clip.expected.size());
  CHECK(encoded.size() == clip.expected.size() + 1);
  CHECK(encoded.back()->IsEOF() && !encoded.back()->GetValidSize());
  encoded.pop_back();
  for (const auto &packet : encoded)
    CHECK(packet->GetType() == Type::Video && packet->GetPtr() && packet->IsValid());
  CHECK(encoded.front()->GetUserFlag() & MediaBuffer::kIntra);
}

static void CDecode(const Clip &clip, CODEC_TYPE_E codec, VIDEO_MODE_E mode) {
  const int ch = VDEC_MAX_CHN_NUM - 1;
  VDEC_CHN_ATTR_S attr = {};
  attr.enCodecType = codec;
  attr.enDecodecMode = VIDEO_DECODEC_SOFTWARE;
  attr.enMode = mode;
  CHECK(!RK_MPI_VDEC_CreateChn(ch, &attr));
  CHECK(RK_MPI_VDEC_CreateChn(ch, &attr) == -RK_ERR_VDEC_EXIST);
  CHECK(clip.packets.size() <= INT_MAX);
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(
      RK_ID_VDEC, ch, static_cast<int>(clip.packets.size())));
  for (size_t i = 0; i <= clip.packets.size(); ++i) {
    auto packet = i < clip.packets.size() ? clip.packets[i] : nullptr;
    CHECK(!packet || packet->GetValidSize() <= UINT32_MAX);
    const auto size = packet ? static_cast<RK_U32>(packet->GetValidSize()) : 0;
    auto in = RK_MPI_MB_CreateBuffer(size ? size : 1, RK_FALSE, 0);
    CHECK(in && RK_MPI_MB_GetPtr(in));
    if (packet) {
      memcpy(RK_MPI_MB_GetPtr(in), packet->GetPtr(), size);
      CHECK(!RK_MPI_MB_SetTimestamp(in, packet->GetUSTimeStamp()));
    }
    CHECK(!RK_MPI_MB_SetSize(in, size));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_VDEC, ch, in));
    CHECK(!RK_MPI_MB_ReleaseBuffer(in));
  }
  for (size_t i = 0; i < clip.expected.size(); ++i) {
    auto out = RK_MPI_SYS_GetMediaBuffer(RK_ID_VDEC, ch, 2000);
    CHECK(out && RK_MPI_MB_GetModeID(out) == RK_ID_VDEC);
    CHECK(RK_MPI_MB_GetChannelID(out) == ch);
    CHECK(RK_MPI_MB_GetTimestamp(out) == 40000ULL * (i + 1));
    MB_IMAGE_INFO_S info = {};
    CHECK(!RK_MPI_MB_GetImageInfo(out, &info));
    CHECK(info.enImgType == IMAGE_TYPE_YUV420P);
    auto &e = clip.expected[i];
    CHECK(int(info.u32Width) == e.width && int(info.u32Height) == e.height);
    CHECK(info.u32HorStride == info.u32Width && info.u32VerStride == info.u32Height);
    CHECK(!RK_MPI_MB_BeginCPUAccess(out, RK_TRUE));
    e.Check(static_cast<uint8_t *>(RK_MPI_MB_GetPtr(out)), RK_MPI_MB_GetSize(out));
    CHECK(!RK_MPI_MB_EndCPUAccess(out, RK_TRUE));
    CHECK(!RK_MPI_MB_ReleaseBuffer(out));
  }
  CHECK(!RK_MPI_VDEC_DestroyChn(ch));
  CHECK(!RK_MPI_VDEC_DestroyChn(ch));
}

static unsigned callback_frames;
static void OnDecodedFrame(MEDIA_BUFFER frame) {
  CHECK(RK_MPI_MB_GetModeID(frame) == RK_ID_VDEC);
  CHECK(RK_MPI_MB_GetTimestamp(frame) == 13);
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_VDEC, 0, 3));
  CHECK(RK_MPI_VDEC_DestroyChn(0) == -RK_ERR_VDEC_BUSY);
  CHECK(RK_MPI_SYS_SendMediaBuffer(RK_ID_VDEC, 0, frame) == -RK_ERR_SYS_BUSY);
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
  ++callback_frames;
}

static void ChannelControls() {
  const int ch = 0;
  VDEC_CHN_ATTR_S attr = {};
  attr.enCodecType = RK_CODEC_TYPE_MJPEG;
  attr.enDecodecMode = VIDEO_DECODEC_SOFTWARE;
  attr.enMode = VIDEO_MODE_FRAME;
  CHECK(!RK_MPI_VDEC_CreateChn(ch, &attr));
  auto packet = RK_MPI_MB_CreateBuffer(sizeof(mjpeg_small), RK_FALSE, 0);
  CHECK(packet && RK_MPI_MB_GetPtr(packet));
  memcpy(RK_MPI_MB_GetPtr(packet), mjpeg_small, sizeof(mjpeg_small));
  CHECK(!RK_MPI_MB_SetSize(packet, sizeof(mjpeg_small)));
  auto send = [&](RK_U64 ts) {
    CHECK(!RK_MPI_MB_SetTimestamp(packet, ts));
    CHECK(!RK_MPI_SYS_DevSendMediaBuffer(RK_ID_VDEC, 0, ch, packet));
  };
  auto receive = [](RK_U64 ts) {
    auto out = RK_MPI_SYS_GetMediaBuffer(RK_ID_VDEC, 0, 0);
    if (!ts) {
      CHECK(!out);
      return;
    }
    CHECK(out && RK_MPI_MB_GetTimestamp(out) == ts);
    CHECK(!RK_MPI_MB_ReleaseBuffer(out));
  };
  CHECK(RK_MPI_SYS_DevSendMediaBuffer(RK_ID_VDEC, 0, ch, nullptr) < 0);
  CHECK(RK_MPI_SYS_DevSendMediaBuffer(RK_ID_VMIX, -1, ch, packet) < 0);
  CHECK(RK_MPI_SYS_SetMediaBufferDepth(RK_ID_VDEC, ch, -1) < 0);
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_VDEC, ch, 4));
  for (int i = 1; i <= 4; ++i)
    send(i);
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_VDEC, ch, 0));
  send(5);
  for (int i = 1; i <= 4; ++i)
    receive(i);
  receive(0);
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_VDEC, ch, 2));
  CHECK(!RK_MPI_SYS_StopGetMediaBuffer(RK_ID_VDEC, ch));
  send(6);
  CHECK(!RK_MPI_SYS_StartGetMediaBuffer(RK_ID_VDEC, ch));
  receive(0);
  MPP_FPS_ATTR_S rate = {30000, 1001, 15000, 1001};
  CHECK(RK_MPI_SYS_SetFrameRate(RK_ID_VDEC, ch, nullptr) < 0);
  CHECK(!RK_MPI_SYS_SetFrameRate(RK_ID_VDEC, ch, &rate));
  for (int i = 7; i <= 10; ++i)
    send(i);
  receive(7);
  receive(9);
  receive(0);
  rate.s32FpsOutNum = rate.s32FpsInNum;
  CHECK(!RK_MPI_SYS_SetFrameRate(RK_ID_VDEC, ch, &rate));
  MPP_RECV_PIC_PARAM_S limit = {1};
  CHECK(RK_MPI_SYS_StartRecvFrame(RK_ID_VDEC, ch, nullptr) < 0);
  CHECK(!RK_MPI_SYS_StartRecvFrame(RK_ID_VDEC, ch, &limit));
  send(11);
  send(12);
  receive(11);
  receive(0);
  CHECK(!RK_MPI_VDEC_DestroyChn(ch));
  const MPP_CHN_S sink = {RK_ID_VDEC, 0, ch};
  CHECK(RK_MPI_SYS_RegisterOutCb(&sink, OnDecodedFrame) == -RK_ERR_SYS_NOTREADY);
  CHECK(!RK_MPI_VDEC_CreateChn(ch, &attr));
  CHECK(!RK_MPI_SYS_RegisterOutCb(&sink, OnDecodedFrame));
  send(13);
  CHECK(callback_frames == 1);
  CHECK(!RK_MPI_VDEC_DestroyChn(ch));
  CHECK(!RK_MPI_VDEC_CreateChn(ch, &attr));
  send(14);
  receive(14);
  CHECK(callback_frames == 1);
  CHECK(!RK_MPI_MB_ReleaseBuffer(packet));
  CHECK(!RK_MPI_VDEC_DestroyChn(ch));
  CHECK(RK_MPI_SYS_StopGetMediaBuffer(RK_ID_VDEC, ch) < 0);
}

static void CheckClip(const Clip &clip, CODEC_TYPE_E codec) {
  fprintf(stderr, "Decoding %s\n", clip.type);
  FlowDecode(clip, false);
  FlowDecode(clip, true);
  auto bytes = Join(clip.packets);
  Split(clip, bytes, bytes.size(), false);
  Split(clip, bytes, 17, true);
  Split(clip, bytes, 1, false);
  CDecode(clip, codec, VIDEO_MODE_FRAME);
  if (codec == RK_CODEC_TYPE_H265 || codec == RK_CODEC_TYPE_H264)
    CDecode(clip, codec, VIDEO_MODE_STREAM);
}

int main() {
  CHECK(!RK_MPI_SYS_Init());
  VDEC_CHN_ATTR_S attr = {};
  attr.enCodecType = RK_CODEC_TYPE_JPEG;
  CHECK(RK_MPI_VDEC_CreateChn(0, nullptr) == -RK_ERR_VDEC_ILLEGAL_PARAM);
  CHECK(RK_MPI_VDEC_CreateChn(0, &attr) == -RK_ERR_VDEC_ILLEGAL_PARAM);
  attr.enMode = VIDEO_MODE_COMPAT;
  CHECK(RK_MPI_VDEC_CreateChn(0, &attr) == -RK_ERR_VDEC_ILLEGAL_PARAM);
  attr.enMode = VIDEO_MODE_FRAME;
  for (int ch : {-1, VDEC_MAX_CHN_NUM}) {
    CHECK(RK_MPI_VDEC_CreateChn(ch, &attr) == -RK_ERR_VDEC_INVALID_CHNID);
    CHECK(RK_MPI_VDEC_DestroyChn(ch) == -RK_ERR_VDEC_INVALID_CHNID);
  }
  CHECK(!REFLECTOR(Decoder)::Create<VideoDecoder>(
      "ffmpeg_vid", "input_data_type=video:h264\nsplit_mode=bad\n"));
  ChannelControls();
  CheckClip(Alternating(VIDEO_H265), RK_CODEC_TYPE_H265);
  CheckClip(Alternating(IMAGE_JPEG), RK_CODEC_TYPE_JPEG);
  CheckClip(Alternating(VIDEO_MJPEG), RK_CODEC_TYPE_MJPEG);
  Clip h264{VIDEO_H264, Encode(), {}};
  if (h264.packets.empty())
    return 77;
  for (int i = 0; i < 12; ++i)
    h264.expected.push_back({128, 64, 32 + 12 * i, 128, 128});
  CheckClip(h264, RK_CODEC_TYPE_H264);
  FlowRoundTrip(h264, true, true);
  FlowRoundTrip(h264, false, false);
  if (const char *hevc = std::getenv("RKMEDIA_TEST_HEVC_ENCODER")) {
    Clip clip{VIDEO_H265, {}, h264.expected};
    // RK3588's HEVC encoder reports a HAL error on the 128x64 AVC fixture.
    if (!strcmp(hevc, "hevc_rkmpp")) {
      for (auto &frame : clip.expected) {
        frame.width = 320;
        frame.height = 240;
      }
    }
    FlowRoundTrip(clip, false, true, hevc);
  }
}
