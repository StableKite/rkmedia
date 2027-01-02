#include "buffer.h"
#include "check.h"
#include "filter.h"
#include "flow.h"
#include "key_string.h"

#include <atomic>
#include <thread>

using namespace easymedia;

int main() {
  const char *name = "through_guard";
  auto filter = REFLECTOR(Filter)::Create<Filter>(name, "allow_through_count=2\n");
  auto input = MediaBuffer::Alloc(1);
  CHECK(filter && input);
  input->SetValidSize(1);
  std::shared_ptr<MediaBuffer> output;
  CHECK(filter->Process(nullptr, output) < 0 && !output);
  for (int i = 0; i < 2; ++i) {
    CHECK(!filter->Process(input, output) && output == input);
    output.reset();
  }
  CHECK(filter->Process(input, output) == 1 && !output);
  CHECK(filter->IoCtrl(0) < 0);
  CHECK(filter->IoCtrl(S_ALLOW_THROUGH_COUNT, static_cast<int *>(nullptr)) < 0);
  int count = 0;
  CHECK(!filter->IoCtrl(S_ALLOW_THROUGH_COUNT, &count));
  CHECK(filter->Process(input, output) == 1);
  count = -1;
  CHECK(!filter->IoCtrl(S_ALLOW_THROUGH_COUNT, &count));
  CHECK(filter->Process(input, output) == 1);
  count = 257;
  CHECK(!filter->IoCtrl(S_ALLOW_THROUGH_COUNT, &count));
  std::atomic<int> passed{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i)
    threads.emplace_back([&] {
      for (int j = 0; j < 512; ++j) {
        std::shared_ptr<MediaBuffer> out;
        const int ret = filter->Process(input, out);
        if (!ret) {
          CHECK(out == input);
          ++passed;
        } else {
          CHECK(ret == 1 && !out);
        }
      }
    });
  for (auto &t : threads)
    t.join();
  CHECK(passed == count);

  std::atomic<bool> start{false};
  std::thread controller([&] {
    while (!start)
      std::this_thread::yield();
    for (int i = 0; i < 1024; ++i) {
      int n = i % 4;
      CHECK(!filter->IoCtrl(S_ALLOW_THROUGH_COUNT, &n));
    }
  });
  start = true;
  for (int i = 0; i < 2048; ++i) {
    output.reset();
    int ret = filter->Process(input, output);
    CHECK((!ret && output == input) || (ret == 1 && !output));
  }
  controller.join();
  for (const char *bad : {"12junk", "9999999999999", "x"}) {
    std::string args = std::string(KEY_ALLOW_THROUGH_COUNT) + "=" + bad + "\n";
    CHECK(!REFLECTOR(Filter)::Create<Filter>(name, args.c_str()));
  }

#ifdef TEST_GUARD_FLOW
  auto args = JoinFlowParam("name=through_guard\n", 1,
                            std::string("allow_through_count=1\n"));
  auto flow = REFLECTOR(Flow)::Create<Flow>("filter", args.c_str());
  CHECK(flow);
  int received = 0;
  flow->SetOutputCallBack(&received, [](void *ctx, std::shared_ptr<MediaBuffer> frame) {
    CHECK(frame && frame->GetValidSize() == 1);
    ++*static_cast<int *>(ctx);
  });
  flow->SendInput(input, 0);
  flow->SendInput(input, 0);
  CHECK(received == 1);
  count = 2;
  CHECK(!flow->Control(S_ALLOW_THROUGH_COUNT, &count));
  for (int i = 0; i < 3; ++i)
    flow->SendInput(input, 0);
  CHECK(received == 3);
#endif
}
