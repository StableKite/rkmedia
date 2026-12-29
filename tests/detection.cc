#include "buffer.h"
#include "check.h"
#include "flow.h"
#include "key_string.h"
#include "media_reflector.h"
#include "media_type.h"
#include "rkmedia_api.h"
#ifdef TEST_DETECTION_ADAPTER
#include "../src/flow/move_detection_flow.h"
#include <occlusion_detect/occlusion_detection.h>
#endif

#include <atomic>
#include <chrono>
#include <climits>
#include <future>
#include <thread>

using namespace easymedia;
static const int width = 640, height = 480;

static std::shared_ptr<Flow> Create(bool motion, std::string count = "1",
                                    std::string rect = "(0,0,640,480)") {
  auto name = motion ? "move_detec" : "occlusion_detec";
  std::string p, args;
  PARAM_STRING_APPEND(p, KEY_NAME, name);
  PARAM_STRING_APPEND(p, KEY_INPUTDATATYPE, IMAGE_NV12);
  PARAM_STRING_APPEND(p, KEY_OUTPUTDATATYPE, "NULL");
  if (motion) {
    PARAM_STRING_APPEND_TO(args, KEY_MD_SINGLE_REF, 1);
    PARAM_STRING_APPEND_TO(args, KEY_MD_ORI_WIDTH, width);
    PARAM_STRING_APPEND_TO(args, KEY_MD_ORI_HEIGHT, height);
    PARAM_STRING_APPEND_TO(args, KEY_MD_DS_WIDTH, width);
    PARAM_STRING_APPEND_TO(args, KEY_MD_DS_HEIGHT, height);
    PARAM_STRING_APPEND_TO(args, KEY_MD_SENSITIVITY, 90);
    PARAM_STRING_APPEND(args, KEY_MD_ROI_CNT, count);
    PARAM_STRING_APPEND(args, KEY_MD_ROI_RECT, rect);
  } else {
    PARAM_STRING_APPEND_TO(args, KEY_OD_WIDTH, width);
    PARAM_STRING_APPEND_TO(args, KEY_OD_HEIGHT, height);
    PARAM_STRING_APPEND_TO(args, KEY_OD_SENSITIVITY, 90);
    PARAM_STRING_APPEND(args, KEY_OD_ROI_CNT, count);
    PARAM_STRING_APPEND(args, KEY_OD_ROI_RECT, rect);
  }
  auto param = JoinFlowParam(p, 1, args);
  return REFLECTOR(Flow)::Create<Flow>(name, param.c_str());
}

// Wait for the worker to release the input so that a full queue cannot drop
// calibration frames. The synthetic pattern uses the active pixels only.
static void Send(const std::shared_ptr<Flow> &flow, int n,
                 PixelFormat fmt = PIX_FMT_NV12, int padding = 0,
                 bool truncate = false) {
  ImageInfo info{fmt, width, height, width + padding, height};
  auto backing =
      MediaBuffer::Alloc(CalPixFmtSize(info), MediaBuffer::MemType::MEM_COMMON);
  CHECK(backing);
  auto bytes = static_cast<uint8_t *>(backing->GetPtr());
  memset(bytes, 128, backing->GetSize());
  int step = fmt == PIX_FMT_NV12 ? 1 : 2;
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width; ++x) {
      auto offset = (y * info.vir_width + x) * step + (fmt == PIX_FMT_UYVY422);
      bytes[offset] = n < 45 ? ((x / 8 + y / 8) % 2) * 210 + 20 : 30;
    }

  auto done = std::make_shared<std::promise<void>>();
  std::shared_ptr<MediaBuffer> image(new ImageBuffer(*backing, info),
                                     [done](MediaBuffer *mb) {
                                       delete mb;
                                       done->set_value();
                                     });
  if (truncate)
    image->SetValidSize(1);
  image->SetAtomicClock(n * 40000);
  flow->SendInput(image, 0);
  image.reset();
  CHECK(done->get_future().wait_for(std::chrono::seconds(5)) ==
        std::future_status::ready);
}

struct Events {
  std::atomic<int> count{0};
  static void Motion(void *p, void *data) {
    auto &ev = *static_cast<MoveDetectEvent *>(data);
    CHECK(ev.info_cnt == 1 && ev.ds_width == width && ev.ds_height == height);
    CHECK(ev.data[0].w == width && ev.data[0].h == height);
    ++static_cast<Events *>(p)->count;
  }
  static void Occlusion(void *p, void *data) {
    auto &ev = *static_cast<OcclusionDetectEvent *>(data);
    CHECK(ev.info_cnt == 1 && ev.img_width == width && ev.img_height == height);
    CHECK(ev.data[0].w == width && ev.data[0].h == height);
    CHECK(ev.data[0].occlusion == 1);
    ++static_cast<Events *>(p)->count;
  }
};

static void Sequence(bool motion) {
  Events events;
  auto flow = Create(motion);
  CHECK(flow);
  flow->SetEventCallBack(&events, motion ? Events::Motion : Events::Occlusion);
  for (int i = 0; i < 80; ++i) {
    Send(flow, i, PIX_FMT_NV12, 16);
    if (i == 44)
      CHECK(!events.count);
  }
  CHECK(events.count > 0);
  printf("%s events = %d\n", motion ? "motion" : "occlusion",
         events.count.load());
}

#ifdef TEST_DETECTION_ADAPTER
// Deterministic vendor functions for testing data layout, control and
// lifetime independently from any particular version of the algorithm.
struct md_ctx {
  int value = 0;
};
struct FakeOD {
  int value = 0;
  bool enabled = true;
};
static std::atomic<int> mdCalls{0}, odCalls{0};
static std::atomic<int> mdValue{0}, odValue{0};
static std::atomic<bool> fullList{false};
static std::atomic<bool> failInit{false};

static bool Changed(void *y) {
  auto p = static_cast<uint8_t *>(y);
  CHECK(p[0] == 30 || p[0] == 20);
  CHECK(p[width] == p[0]);
  CHECK(p[width - 1] == (p[0] == 30 ? 30 : 230));
  CHECK(p[(height - 1) * width + width - 1] == p[0]);
  return p[0] == 30;
}

extern "C" {
md_ctx *move_detection_init(int, int, int, int, int) {
  return failInit ? nullptr : new md_ctx;
}
int move_detection_set_sensitivity(md_ctx *ctx, int value) {
  ctx->value = value;
  return 0;
}
void move_detection_deinit(md_ctx *ctx) { delete ctx; }
void move_detection(md_ctx *ctx, void *y, ROI_INFO *roi, INFO_LIST *info) {
  ++mdCalls;
  mdValue = ctx->value;
  bool changed = Changed(y);
  for (int i = 0; roi[i].flag; ++i) {
    CHECK(i < 4096);
    roi[i].is_move = changed;
  }
  if (fullList)
    for (int i = 0; i < 4096; ++i)
      info[i].flag = 1;
}
od_ctx occlusion_detection_init(int, int) {
  return failInit ? nullptr : new FakeOD;
}
int occlusion_detection_deinit(od_ctx ctx) {
  delete static_cast<FakeOD *>(ctx);
  return 0;
}
int occlusion_detection(od_ctx ctx, void *y, OD_ROI_INFO *roi, int count) {
  ++odCalls;
  auto state = static_cast<FakeOD *>(ctx);
  odValue = state->value;
  CHECK(count >= 0 && count <= 10);
  auto changed = Changed(y);
  for (int i = 0; i < count; ++i)
    roi[i].occlusion = state->enabled && changed;
  return 0;
}
int occlusion_set_sensitivity(od_ctx ctx, int value) {
  static_cast<FakeOD *>(ctx)->value = value;
  return 0;
}
int occlusion_detection_enable_switch(od_ctx ctx, int enable, int) {
  static_cast<FakeOD *>(ctx)->enabled = enable;
  return 0;
}
int occlusion_refresh_bg(od_ctx) { return 0; }
}

static void Controls(bool motion) {
  auto sensitivity = motion ? S_MD_SENSITIVITY : S_OD_SENSITIVITY;
  auto region = motion ? S_MD_ROI_RECTS : S_OD_ROI_RECTS;
  auto enable = motion ? S_MD_ROI_ENABLE : S_OD_ROI_ENABLE;
  auto &value = motion ? mdValue : odValue;
  auto &calls = motion ? mdCalls : odCalls;
  auto flow = Create(motion);
  CHECK(flow);
  CHECK(flow->Control(sensitivity, 57) == 0);
  Send(flow, 0);
  CHECK(value == 57);
  CHECK(flow->Control(sensitivity, 101) < 0);
  CHECK(flow->Control(sensitivity, 0) < 0);
  CHECK(flow->Control(region, static_cast<ImageRect *>(nullptr), 1) < 0);
  ImageRect r{0, 0, width, height};
  CHECK(flow->Control(region, &r, 0) < 0);
  CHECK(flow->Control(region, &r, motion ? 4097 : 11) < 0);
  ImageRect invalid{width, 0, INT_MAX, height};
  CHECK(flow->Control(region, &invalid, 1) < 0);
  CHECK(flow->Control(region, &r, 1) == 0);
  CHECK(flow->Control(enable, 1) == 0);
  Send(flow, 1, PIX_FMT_UYVY422, 16);
  Send(flow, 2, PIX_FMT_YUYV422);
  CHECK(value == 57);
  int before = calls;
  Send(flow, 3, PIX_FMT_NV12, 0, true);
  CHECK(calls == before);
  CHECK(!Create(motion, "bad"));
  CHECK(!Create(motion, "-1"));
  CHECK(!Create(motion, "1", "(0,0,641,480)"));
  CHECK(!Create(motion, "2"));
  CHECK(Create(motion, "0", ""));
  failInit = true;
  CHECK(!Create(motion));
  failInit = false;

  std::atomic<bool> stop{false};
  std::thread updater([&] {
    for (int i = 0; !stop; i = (i + 1) % 100) {
      CHECK(!flow->Control(region, &r, 1));
      CHECK(!flow->Control(sensitivity, i + 1));
      CHECK(!flow->Control(enable, i % 2));
      std::this_thread::yield();
    }
  });
  for (int i = 0; i < 12; ++i)
    Send(flow, i);
  stop = true;
  updater.join();
}

static void Results() {
  auto f = std::static_pointer_cast<MoveDetectionFlow>(Create(true));
  CHECK(f);
  auto pending = std::async(std::launch::async,
                            [&] { return f->LookForMdResult(40000, 2000000); });
  CHECK(pending.wait_for(std::chrono::milliseconds(10)) ==
        std::future_status::timeout);
  Send(f, 1);
  auto first = pending.get();
  CHECK(first && !first->GetValidSize());
  Send(f, 2);
  CHECK(f->LookForMdResult(40000, 0) == first);
  CHECK(f->LookForMdResult(40001, 1) == first);
  CHECK(f->LookForMdResult(INT64_MIN, 1000) == first);
  CHECK(!f->LookForMdResult(10000000, 0));
  for (int n = 3; n <= 11; ++n)
    Send(f, n);
  CHECK(!f->LookForMdResult(40000, 0));
  fullList = true;
  Send(f, 12);
  fullList = false;
  auto result = f->LookForMdResult(480000, 0);
  CHECK(result && result->GetValidSize() == 4097 * sizeof(INFO_LIST));
  CHECK(!static_cast<INFO_LIST *>(result->GetPtr())[4096].flag);
}
#endif

struct Channel {
  bool motion;
  std::promise<void> received;

  static void Callback(void *opaque, void *data) {
    auto &c = *static_cast<Channel *>(opaque);
    if (c.motion) {
      auto &event = *static_cast<MD_EVENT_S *>(data);
      CHECK(event.u16Cnt == 1 && event.u32Width == width);
      CHECK(event.stRects[0].u32Height == height);
      CHECK(RK_MPI_ALGO_MD_DestroyChn(0) == -RK_ERR_ALGO_MD_BUSY);
    } else {
      auto &event = *static_cast<OD_EVENT_S *>(data);
      CHECK(event.u16Cnt == 1 && event.u32Height == height);
      CHECK(event.stRects[0].u32Width == width && event.u16Occlusion[0]);
      CHECK(RK_MPI_ALGO_OD_DestroyChn(0) == -RK_ERR_ALGO_OD_BUSY);
    }
    MPP_CHN_S ch{c.motion ? RK_ID_ALGO_MD : RK_ID_ALGO_OD, 0, 0};
    CHECK(!RK_MPI_SYS_RegisterEventCb(&ch, nullptr, nullptr));
    c.received.set_value();
  }
};

static void Api(bool motion) {
  Channel state{motion, {}};
  MPP_CHN_S ch{motion ? RK_ID_ALGO_MD : RK_ID_ALGO_OD, 0, 0};
  CHECK(RK_MPI_SYS_RegisterEventCb(&ch, &state, Channel::Callback) ==
        -RK_ERR_SYS_NOTREADY);
  RECT_S roi{0, 0, width, height};
  if (motion) {
    ALGO_MD_ATTR_S md{};
    md.imageType = IMAGE_TYPE_NV12;
    md.u32Width = width;
    md.u32Height = height;
    md.u16Sensitivity = 90;
    CHECK(!RK_MPI_ALGO_MD_CreateChn(0, &md));
    CHECK(RK_MPI_ALGO_MD_CreateChn(0, &md) == -RK_ERR_ALGO_MD_EXIST);
    CHECK(!RK_MPI_ALGO_MD_SetRegions(0, &roi, 1));
    RECT_S invalid{1, 0, width, height};
    CHECK(RK_MPI_ALGO_MD_SetRegions(0, &invalid, 1) ==
          -RK_ERR_ALGO_MD_ILLEGAL_PARAM);
    CHECK(!RK_MPI_ALGO_MD_EnableSwitch(0, RK_FALSE));
    CHECK(!RK_MPI_ALGO_MD_EnableSwitch(0, RK_TRUE));
  } else {
    ALGO_OD_ATTR_S od{};
    od.enImageType = IMAGE_TYPE_NV12;
    od.u32Width = width;
    od.u32Height = height;
    od.u16Sensitivity = 90;
    od.u16RoiCnt = 1;
    od.stRoiRects[0] = roi;
    CHECK(!RK_MPI_ALGO_OD_CreateChn(0, &od));
    CHECK(RK_MPI_ALGO_OD_CreateChn(0, &od) == -RK_ERR_ALGO_OD_EXIST);
    CHECK(!RK_MPI_ALGO_OD_EnableSwitch(0, RK_FALSE));
    CHECK(!RK_MPI_ALGO_OD_EnableSwitch(0, RK_TRUE));
  }
  CHECK(!RK_MPI_SYS_RegisterEventCb(&ch, &state, Channel::Callback));

  MB_POOL_PARAM_S params{};
  params.u32Cnt = 1;
  params.enMediaType = MB_TYPE_IMAGE;
  params.stImageInfo = {width, height, width, height, IMAGE_TYPE_NV12};
  auto pool = RK_MPI_MB_POOL_Create(&params);
  CHECK(pool);
  auto done = state.received.get_future();
  // A single pooled buffer makes each acquisition wait for the worker to
  // finish the preceding frame. No sleep or assumed camera rate is needed.
  for (int i = 0; i < 80; ++i) {
    auto frame = RK_MPI_MB_POOL_GetBuffer(pool, RK_TRUE);
    CHECK(frame);
    auto bytes = static_cast<uint8_t *>(RK_MPI_MB_GetPtr(frame));
    if (i == 0) {
      memset(bytes, 128, width * height * 3 / 2);
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
          bytes[y * width + x] = ((x / 8 + y / 8) % 2) * 210 + 20;
    } else if (i == 45) {
      CHECK(done.wait_for(std::chrono::milliseconds(0)) ==
            std::future_status::timeout);
      memset(bytes, 30, width * height);
    }
    CHECK(!RK_MPI_SYS_SendMediaBuffer(ch.enModId, 0, frame));
    CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
  }
  CHECK(done.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(!RK_MPI_MB_POOL_Destroy(pool));
  CHECK(
      !(motion ? RK_MPI_ALGO_MD_DestroyChn(0) : RK_MPI_ALGO_OD_DestroyChn(0)));
  CHECK(RK_MPI_SYS_RegisterEventCb(&ch, nullptr, nullptr) ==
        -RK_ERR_SYS_NOTREADY);
}

int main() {
  CHECK(!RK_MPI_SYS_Init());
#ifdef TEST_DETECTION_ADAPTER
  Controls(false);
  Controls(true);
  Results();
#endif
#ifdef TEST_OCCLUSION
  Sequence(false);
  Api(false);
#endif
#ifdef TEST_MOTION
  Sequence(true);
  Api(true);
#endif
}
