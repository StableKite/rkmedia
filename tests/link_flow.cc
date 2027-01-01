#include "link_config.h"

#include "buffer.h"
#include "check.h"
#include "flow.h"
#include "key_string.h"

#include <atomic>
#include <climits>
#include <cstring>

using namespace easymedia;

static std::shared_ptr<Flow> Link(const char *type) {
  std::string args;
  PARAM_STRING_APPEND(args, KEY_INPUTDATATYPE, type);
  return REFLECTOR(Flow)::Create<Flow>("link_flow", args.c_str());
}

static std::atomic<int> videos(0), audios(0), pictures(0);

static void Video(unsigned char *ptr, unsigned size, int64_t time, int intra) {
  CHECK(ptr && size == 1 && *ptr == 42 && time == 123 && intra == 1);
  ++videos;
}

static void Audio(unsigned char *ptr, unsigned size, int64_t time) {
  CHECK(ptr && size == 1 && *ptr == 42 && time == 123);
  ++audios;
}

static void Picture(unsigned char *ptr, unsigned size, int type, const char *id) {
  CHECK(ptr && size == 1 && *ptr == 42 && type == 0 && !id);
  ++pictures;
}

static void TestBytes() {
  auto video = Link(VIDEO_H264);
  auto audio = Link(AUDIO_AAC);
  auto picture = Link(IMAGE_JPEG);
  CHECK(video && audio && picture);
  auto mb = MediaBuffer::Alloc(1);
  CHECK(mb && mb->GetPtr());
  *static_cast<unsigned char *>(mb->GetPtr()) = 42;
  mb->SetUSTimeStamp(123);
  mb->SetUserFlag(MediaBuffer::kIntra);
  mb->SetValidSize(1);
  video->SetVideoHandler(Video);
  audio->SetAudioHandler(Audio);
  picture->SetCaptureHandler(Picture);
  video->SendInput(mb, 0);
  audio->SendInput(mb, 0);
  picture->SendInput(mb, 0);
  CHECK(videos == 1 && audios == 1 && pictures == 1);
  mb->SetValidSize(2);
  video->SendInput(mb, 0);
#if SIZE_MAX > UINT_MAX
  mb->SetSize(SIZE_MAX);
  mb->SetValidSize(SIZE_MAX);
  audio->SendInput(mb, 0);
#endif
  mb->SetSize(1);
  mb->SetValidSize(1);
  auto missing = std::make_shared<MediaBuffer>(nullptr, 1);
  missing->SetValidSize(1);
  picture->SendInput(missing, 0);
  CHECK(videos == 1 && audios == 1 && pictures == 1);

  auto play = +[](Flow *) {};
  std::thread replace([&] {
    for (int i = 0; i < 1000; ++i) {
      video->SetVideoHandler(i % 2 ? Video : nullptr);
      audio->SetAudioHandler(i % 2 ? Audio : nullptr);
      picture->SetCaptureHandler(i % 2 ? Picture : nullptr);
      video->SetPlayVideoHandler(i % 2 ? play : nullptr);
      audio->SetPlayAudioHandler(i % 2 ? play : nullptr);
    }
  });
  for (int i = 0; i < 1000; ++i) {
    video->SendInput(mb, 0);
    audio->SendInput(mb, 0);
    picture->SendInput(mb, 0);
    auto v = video->GetPlayVideoHandler();
    auto a = audio->GetPlayAudioHandler();
    CHECK((!v || v == play) && (!a || a == play));
  }
  replace.join();
}

struct Context {
  int id;
  const char *model;
  Flow *flow;
  int calls;
};

template <int Id>
static void Results(void *opaque, int type, void *ptr, int size) {
  auto *context = static_cast<Context *>(opaque);
  CHECK(context && context->id == Id && type == LINK_NNDATA && size == 1);
  auto *data = static_cast<linknndata_s *>(ptr);
  CHECK(data && data->timestamp > 0 && data->size == 1);
  CHECK(!strcmp(data->nn_model_name, context->model));
  CHECK(data->rknn_result && data->rknn_result->img_w == 16);
  data->rknn_result->img_w = 0;
  ++context->calls;
  // A handler can query its registration without taking a recursive lock.
  CHECK(context->flow->GetUserCallBack() && context->flow->GetUserHandler());
}

static void TestResults(const char *name) {
  auto flow = Link((std::string(NN_MODEL_PREFIX) + name).c_str());
  CHECK(flow);
  auto image = std::make_shared<ImageBuffer>();
  image->GetImageInfo().pix_fmt = PIX_FMT_NV12;
  RknnResult result = {};
  result.img_w = 16;
  image->GetRknnResult().push_back(result);
  std::shared_ptr<MediaBuffer> mb = image;
  Context first{1, name, flow.get(), 0}, second{2, name, flow.get(), 0};
  flow->SetUserCallBack(&first, Results<1>);
  flow->SendInput(mb, 0);
  CHECK(first.calls == 1);
  auto plain = std::make_shared<MediaBuffer>();
  plain->SetType(Type::Image);
  flow->SendInput(plain, 0);
  CHECK(first.calls == 1);
  std::thread replace([&] {
    for (int i = 0; i < 2000; ++i) {
      flow->SetUserCallBack(&first, Results<1>);
      flow->SetUserCallBack(&second, Results<2>);
    }
  });
  for (int i = 0; i < 2000; ++i)
    flow->SendInput(mb, 0);
  replace.join();
  CHECK(first.calls + second.calls == 2001);
  CHECK(image->GetRknnResult().front().img_w == 16);
  image->GetRknnResult().clear();
  flow->SetUserCallBack(flow.get(), [](void *p, int, void *ptr, int n) {
    auto *empty = static_cast<linknndata_s *>(ptr);
    CHECK(n == 1 && empty->size == 0 && !empty->rknn_result);
    static_cast<Flow *>(p)->SetUserCallBack(nullptr, nullptr);
  });
  flow->SendInput(mb, 0);
  CHECK(!flow->GetUserCallBack() && !flow->GetUserHandler());
  flow->SetUserCallBack(nullptr, nullptr);
  flow->SendInput(mb, 0);
  CHECK(first.calls + second.calls == 2001);
}

int main() {
  TestResults("detector");
  std::thread a(TestResults, "first");
  std::thread b(TestResults, "second");
  a.join();
  b.join();
  TestBytes();
  CHECK(!Link("") && !Link("xvideo:h264") && !Link("nn_model:"));
}
