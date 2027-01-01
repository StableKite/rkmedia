#include "buffer.h"
#include "check.h"
#include "encoder.h"
#include "flow.h"
#include "key_string.h"
#include "media_config.h"
#include "../src/motion_metadata.h"
#ifdef TEST_SMART_ENCODER
#include "../src/flow/move_detection_flow.h"
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <thread>

using namespace easymedia;
using Buffer = std::shared_ptr<MediaBuffer>;

namespace easymedia {

// Capture the requests seen by an encoder that processes them on its worker.
class ProbeEncoder final : public VideoEncoder {
public:
  explicit ProbeEncoder(const char *) {}
  using VideoEncoder::HasChangeReq;
  using VideoEncoder::PeekChange;
  static const char *GetCodecName() { return "video_probe"; }
  bool Init() override { return true; }
  int SendInput(const Buffer &) override { return -ENOSYS; }
  Buffer FetchOutput() override { return nullptr; }
  void QueryChange(uint32_t change, void *out, int32_t size) override {
    CHECK(change == kMoveDetectionFlow && size == sizeof(int));
    *static_cast<int *>(out) = smart;
  }
  int Process(const Buffer &input, Buffer &out, Buffer extra) override {
    while (HasChangeReq()) {
      auto change = PeekChange();
      if (change.first == kROICfgChange) {
        CHECK(change.second->GetSize() == 2 * sizeof(EncROIRegion));
        auto roi = static_cast<EncROIRegion *>(change.second->GetPtr());
        CHECK(roi && roi[0].quality == -2 && roi[1].x == 16);
        ++regions;
      } else if (change.first == kMoveDetectionFlow) {
        smart = change.second->GetPtr() != nullptr;
      } else if (change.first == kGopChange) {
        GetConfig().vid_cfg.gop_size = change.second->GetValue();
      } else {
        CHECK(false);
      }
    }
    CHECK(input && input->GetPixelFormat() == PIX_FMT_NV12);
    CHECK(input->GetPtr() == expected);
    bool has_motion = false;
#ifdef TEST_SMART_ENCODER
    if (auto mb = GetMotionResult(*input)) {
      has_motion = mb->GetValidSize() == 2 * sizeof(INFO_LIST);
    }
#endif
    CHECK(out && !extra);
    out->SetValidSize(1);
    out->SetUserFlag((smart ? 1 : 0) | (has_motion ? 2 : 0));
    return 0;
  }
  static std::atomic<int> regions;
  static void *expected;

private:
  bool smart = false;
};

std::atomic<int> ProbeEncoder::regions{0};
void *ProbeEncoder::expected = nullptr;

DEFINE_VIDEO_ENCODER_FACTORY(ProbeEncoder)
const char *FACTORY(ProbeEncoder)::ExpectedInputDataType() {
  return IMAGE_NV12;
}
const char *FACTORY(ProbeEncoder)::OutPutDataType() { return VIDEO_H264; }
} // namespace easymedia

static const ImageInfo info = {PIX_FMT_NV12, 64, 64, 64, 64};

static std::shared_ptr<Flow> Create(std::string merge, std::string roi,
                                    bool omit = false) {
  std::string outer;
  PARAM_STRING_APPEND(outer, KEY_NAME, "video_probe");
  PARAM_STRING_APPEND(outer, KEY_INPUTDATATYPE, IMAGE_NV12);
  PARAM_STRING_APPEND(outer, KEY_OUTPUTDATATYPE, VIDEO_H264);
  PARAM_STRING_APPEND(outer, KEY_NEED_EXTRA_MERGE, merge);
  MediaConfig cfg = {};
  cfg.type = Type::Video;
  cfg.vid_cfg.image_cfg.image_info = info;
  cfg.vid_cfg.image_cfg.codec_type = CODEC_TYPE_H264;
  cfg.vid_cfg.frame_rate = cfg.vid_cfg.frame_in_rate = 30000;
  cfg.vid_cfg.frame_rate_den = cfg.vid_cfg.frame_in_rate_den = 1001;
  auto args = to_param_string(cfg, VIDEO_H264);
  PARAM_STRING_APPEND(args, KEY_ROI_REGIONS, roi);
  auto params = omit ? outer : JoinFlowParam(outer, 1, args);
  return REFLECTOR(Flow)::Create<Flow>("video_enc", params.c_str());
}

struct Output {
  std::mutex lock;
  std::condition_variable cv;
  bool ready = false;
  uint32_t flags = 0;
  static void Receive(void *handler, Buffer result) {
    auto &out = *static_cast<Output *>(handler);
    std::lock_guard<std::mutex> guard(out.lock);
    out.flags = result->GetUserFlag();
    out.ready = true;
    out.cv.notify_one();
  }
  uint32_t Encode(std::shared_ptr<Flow> &flow, Buffer input) {
    flow->SendInput(input, 0);
    std::unique_lock<std::mutex> guard(lock);
    CHECK(cv.wait_for(guard, std::chrono::seconds(5), [&] { return ready; }));
    ready = false;
    return flags;
  }
};

#ifdef TEST_SMART_ENCODER
struct md_ctx {};
extern "C" {
md_ctx *move_detection_init(int, int, int, int, int) { return new md_ctx; }
int move_detection_set_sensitivity(md_ctx *, int) { return 0; }
void move_detection_deinit(md_ctx *md) { delete md; }
void move_detection(md_ctx *, void *, ROI_INFO *, INFO_LIST *result) {
  result[0].flag = 1;
}
}

static std::shared_ptr<Flow> Motion(Buffer image) {
  std::string p, args;
  PARAM_STRING_APPEND(p, KEY_NAME, "move_detec");
  PARAM_STRING_APPEND(p, KEY_INPUTDATATYPE, IMAGE_NV12);
  PARAM_STRING_APPEND(p, KEY_OUTPUTDATATYPE, "NULL");
  PARAM_STRING_APPEND_TO(args, KEY_MD_SINGLE_REF, 1);
  PARAM_STRING_APPEND_TO(args, KEY_MD_ORI_WIDTH, info.width);
  PARAM_STRING_APPEND_TO(args, KEY_MD_ORI_HEIGHT, info.height);
  PARAM_STRING_APPEND_TO(args, KEY_MD_DS_WIDTH, info.width);
  PARAM_STRING_APPEND_TO(args, KEY_MD_DS_HEIGHT, info.height);
  PARAM_STRING_APPEND_TO(args, KEY_MD_ROI_CNT, 0);
  auto params = JoinFlowParam(p, 1, args);
  auto md = REFLECTOR(Flow)::Create<Flow>("move_detec", params.c_str());
  CHECK(md);
  md->SendInput(image, 0);
  CHECK(std::static_pointer_cast<MoveDetectionFlow>(md)->LookForMdResult(
      image->GetAtomicClock(), 3000000));
  return md;
}
#endif

static void TestChangeQueue() {
  ProbeEncoder encoder(nullptr);
  using Param = std::shared_ptr<ParameterBuffer>;
  auto region = [](uint32_t id) {
    auto p = std::make_shared<ParameterBuffer>(sizeof(OsdRegionData));
    auto data = static_cast<OsdRegionData *>(p->GetPtr());
    CHECK(data);
    *data = {};
    data->region_id = id;
    return p;
  };
  // Replacing an OSD can release an owner which calls back into the queue.
  bool released = false;
  auto old = region(0);
  auto alias = old.get();
  Param owner(alias, [&, old](ParameterBuffer *ptr) {
    CHECK(ptr == old.get());
    CHECK(encoder.HasChangeReq());
    released = true;
  });
  encoder.RequestChange(VideoEncoder::kOSDDataChange, std::move(owner));
  auto other = region(1);
  auto latest = region(0);
  encoder.RequestChange(VideoEncoder::kOSDDataChange, other);
  encoder.RequestChange(VideoEncoder::kOSDDataChange, latest);
  CHECK(released);
  CHECK(encoder.PeekChange().second == other);
  CHECK(encoder.PeekChange().second == latest);
  CHECK(!encoder.HasChangeReq());
  encoder.RequestChange(VideoEncoder::kForceIdrFrame, nullptr);
  auto force = encoder.PeekChange();
  CHECK(force.first == VideoEncoder::kForceIdrFrame);
  CHECK(force.second && !force.second->GetValue());

  for (int i = 0; i < 53; ++i) {
    auto p = std::make_shared<ParameterBuffer>();
    p->SetValue(i);
    encoder.RequestChange(VideoEncoder::kGopChange, p);
  }
  for (int i = 3; i < 53; ++i) {
    auto p = encoder.PeekChange();
    CHECK(p.first == VideoEncoder::kGopChange);
    CHECK(p.second && p.second->GetValue() == i);
  }
  CHECK(!encoder.PeekChange().second);
  encoder.RequestChange(VideoEncoder::kOSDDataChange, nullptr);
  encoder.RequestChange(VideoEncoder::kOSDDataChange,
                        std::make_shared<ParameterBuffer>(1));
  CHECK(!encoder.HasChangeReq());
}

int main() {
  TestChangeQueue();
  Output result;
  auto enc = Create("0", "(0,0,16,16,0,-2,0,1,1)(16,0,16,16,0,0,0,1,1)");
  CHECK(enc);
  enc->SetOutputCallBack(&result, Output::Receive);
  auto image = std::make_shared<ImageBuffer>(
      MediaBuffer::Alloc2(CalPixFmtSize(info)), info);
  CHECK(image->GetPtr());
  auto lease = std::make_shared<int>(42);
  image->SetRelatedSPtr(lease, 0);
  CHECK(!GetMotionResult(*image));
  auto metadata = std::make_shared<MediaBuffer>();
  auto tagged = WithMotionResult(image, metadata);
  CHECK(GetMotionResult(*tagged) == metadata);
  CHECK(tagged->GetPtr() == image->GetPtr());
  tagged->SetRelatedSPtr(lease, 0);
  CHECK(!GetMotionResult(*tagged));
  tagged.reset();
  ProbeEncoder::expected = image->GetPtr();
  image->SetAtomicClock(123456);
  CHECK(!result.Encode(enc, image));
  CHECK(ProbeEncoder::regions == 1);
#ifdef TEST_SMART_ENCODER
  std::shared_ptr<Flow> off;
  auto md = Motion(image);
  md->SetFlowTag("custom motion tag");
  auto wrong = std::make_shared<Flow>();
  wrong->SetFlowTag("MDFlow");
  std::shared_ptr<Flow> other = wrong;
  CHECK(video_encoder_set_move_detection(enc, other) < 0);
  std::weak_ptr<Flow> observer = md;
  CHECK(!video_encoder_set_move_detection(enc, md));
  md.reset();
  CHECK(!observer.expired());
  CHECK(result.Encode(enc, image) == 1);
  CHECK(result.Encode(enc, image) == 3);
  CHECK(image->GetRelatedSPtrs().size() == 1);
  CHECK(image->GetRelatedSPtrs()[0] == lease);
  CHECK(!video_encoder_set_move_detection(enc, off));
  CHECK(!result.Encode(enc, image));
  CHECK(observer.expired());
  CHECK(video_encoder_set_move_detection(enc, enc) < 0);
  md = Motion(image);
#endif

  CHECK(!Create("0", "(1,2)"));
  CHECK(!Create("not-an-int", ""));
  CHECK(!Create("0", "", true));
  std::atomic<bool> stop{false};
  std::thread inspect([&] {
    while (!stop) {
      std::string dump;
      enc->Dump(dump);
      CHECK(dump.find("30000/1001") != std::string::npos);
      std::this_thread::yield();
    }
  });
  for (int i = 1; i <= 30; ++i) {
    CHECK(!video_encoder_set_gop_size(enc, i));
#ifdef TEST_SMART_ENCODER
    CHECK(!video_encoder_set_move_detection(enc, i % 2 ? md : off));
#endif
    result.Encode(enc, image);
  }
  stop = true;
  inspect.join();
  CHECK(image->GetRelatedSPtrs().size() == 1);
  CHECK(image->GetRelatedSPtrs()[0] == lease);
}
