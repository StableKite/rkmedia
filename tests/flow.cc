#include "buffer.h"
#include "check.h"
#include "filter.h"
#include "flow.h"
#include "key_string.h"

#include <chrono>
#include <climits>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace easymedia;

class Queue : public Flow {
public:
  explicit Queue(InputMode mode) {
    SlotMap slots;
    slots.thread_model = Model::ASYNCCOMMON;
    slots.mode_when_full = mode;
    slots.input_slots = {0};
    slots.input_maxcachenum = {1};
    slots.process = Receive;
    CHECK(InstallSlotMap(slots, "queue-test", 0));
  }
  ~Queue() override { StopAllThread(); }

  void Push(int id) {
    auto input = MediaBuffer::Alloc(1);
    CHECK(input);
    input->SetUSTimeStamp(id);
    SendInput(input, 0);
  }

  void WaitFor(size_t count) {
    std::unique_lock<std::mutex> lock(mutex);
    CHECK(cond.wait_for(lock, std::chrono::seconds(5),
                        [&] { return frames.size() >= count; }));
  }

  void Resume() {
    std::lock_guard<std::mutex> lock(mutex);
    paused = false;
    cond.notify_all();
  }

  void CheckLast(int id) {
    WaitFor(2);
    std::lock_guard<std::mutex> lock(mutex);
    CHECK(frames.size() == 2 && frames[0] == 1 && frames[1] == id);
  }

private:
  static bool Receive(Flow *flow, MediaBufferVector &buffers) {
    auto *q = static_cast<Queue *>(flow);
    CHECK(buffers.size() == 1 && buffers[0]);
    std::unique_lock<std::mutex> lock(q->mutex);
    q->frames.push_back(buffers[0]->GetUSTimeStamp());
    q->cond.notify_all();
    q->cond.wait(lock, [q] { return !q->paused; });
    return true;
  }

  bool paused = true;
  std::mutex mutex;
  std::condition_variable cond;
  std::vector<int64_t> frames;
};

static void TestFullQueue(InputMode mode) {
  Queue q(mode);
  q.Push(1);
  q.WaitFor(1);
  q.Push(2);
  unsigned total, used;
  CHECK(!q.GetCachedBufferNum(total, used) && total == 2 && used == 2);
  if (mode == InputMode::BLOCKING) {
    std::thread sender([&] { q.Push(3); });
    // Clear must release a waiting producer and preserve its next frame.
    q.ClearCachedBuffers();
    sender.join();
  } else {
    q.Push(3);
  }
  q.Resume();
  q.CheckLast(mode == InputMode::DROPCURRENT ? 2 : 3);
}

static void TestConcurrency() {
  Queue q(InputMode::BLOCKING);
  q.Resume();
  std::thread a([&] {
    for (int i = 0; i < 1000; ++i)
      q.Push(i);
  });
  std::thread b([&] {
    for (int i = 0; i < 1000; ++i)
      q.Push(i + 1000);
  });
  for (int i = 0; i < 1000; ++i) {
    unsigned total, used;
    CHECK(!q.GetCachedBufferNum(total, used) && used <= total);
    std::string info;
    q.DumpBase(info);
    CHECK(!info.empty());
  }
  a.join();
  b.join();
  q.WaitFor(2000);
}

class Source : public Flow {
public:
  Source() { CHECK(SetAsSource({0, 1}, void_transaction00, "source-test")); }
  int Connections() {
    AutoLockMutex guard(*source_start_cond_mtx);
    return down_flow_num;
  }
};

static void TestConnections() {
  Source src;
  auto a = std::make_shared<Queue>(InputMode::BLOCKING);
  auto b = std::make_shared<Queue>(InputMode::BLOCKING);
  CHECK(!src.AddDownFlow(nullptr, 0, 0));
  CHECK(!src.AddDownFlow(a, -1, 0));
  CHECK(!src.AddDownFlow(a, 0, 1));
  CHECK(src.AddDownFlow(a, 0, 0));
  CHECK(src.AddDownFlow(a, 0, 0));
  CHECK(src.Connections() == 1);
  src.RemoveDownFlow(b);
  CHECK(src.Connections() == 1);
  CHECK(src.AddDownFlow(a, 1, 0));
  CHECK(src.AddDownFlow(b, 1, 0));
  CHECK(src.Connections() == 3);
  src.RemoveDownFlow(a);
  src.RemoveDownFlow(a);
  CHECK(src.Connections() == 1);
  src.RemoveDownFlow(b);
  CHECK(src.Connections() == 0);
}

static void TestBufferRelease() {
  Queue q(InputMode::DROPFRONT);
  q.Push(1);
  q.WaitFor(1);
  bool released = false;
  auto second = std::shared_ptr<MediaBuffer>(new MediaBuffer, [&](MediaBuffer *p) {
    unsigned total, used;
    CHECK(!q.GetCachedBufferNum(total, used));
    delete p;
    released = true;
  });
  q.SendInput(second, 0);
  second.reset();
  q.Push(3);
  CHECK(released);
  q.Resume();
  q.CheckLast(3);
}

class Timer : public Flow {
public:
  Timer() {
    SlotMap slots;
    slots.thread_model = Model::ASYNCATOMIC;
    slots.input_slots = {0};
    slots.process = [](Flow *flow, MediaBufferVector &) {
      auto *timer = static_cast<Timer *>(flow);
      std::lock_guard<std::mutex> lock(timer->mutex);
      timer->started = true;
      timer->cond.notify_one();
      return true;
    };
    slots.interval = 60000;
    CHECK(InstallSlotMap(slots, "timer-test", 0));
  }
  ~Timer() override { StopAllThread(); }
  void WaitForStart() {
    std::unique_lock<std::mutex> lock(mutex);
    CHECK(cond.wait_for(lock, std::chrono::seconds(5), [&] { return started; }));
  }

private:
  std::mutex mutex;
  std::condition_variable cond;
  bool started = false;
};

class Routes : public Flow {
public:
  using Flow::SetOutput;
  ~Routes() override { StopAllThread(); }
  bool Install(SlotMap &map) { return InstallSlotMap(map, "route", 0); }
  void AddRoute(int slot, Model model = Model::SYNC) {
    SlotMap map;
    map.thread_model = model;
    map.input_slots = map.output_slots = {slot};
    map.process = [](Flow *flow, MediaBufferVector &in) {
      auto *routes = static_cast<Routes *>(flow);
      CHECK(in.size() == 1);
      if (in[0])
        return routes->SetOutput(in[0], static_cast<int>(in[0]->GetUSTimeStamp()));
      std::lock_guard<std::mutex> guard(routes->mutex);
      ++routes->ticks;
      routes->cond.notify_one();
      return true;
    };
    map.interval = 1;
    CHECK(Install(map));
  }
  void WaitTicks(int n) {
    std::unique_lock<std::mutex> lock(mutex);
    CHECK(cond.wait_for(lock, std::chrono::seconds(5), [&] { return ticks >= n; }));
  }
  void CheckSettings() {
    CHECK(v_input.at(3).max_cache_num == 2 && !v_input.at(3).fetch_block);
    CHECK(v_input.at(0).max_cache_num == 5 && v_input.at(0).fetch_block);
    CHECK(downflowmap.at(4).hold_input == HoldInputMode::HOLD_INPUT);
    CHECK(downflowmap.at(1).hold_input == HoldInputMode::NONE);
  }
  int ticks = 0;
  std::mutex mutex;
  std::condition_variable cond;
};

static void TestCycles() {
  auto a = std::make_shared<Routes>();
  auto b = std::make_shared<Routes>();
  auto c = std::make_shared<Routes>();
  for (auto node : {a, b, c})
    node->AddRoute(0);
  CHECK(a->AddDownFlow(b, 0, 0));
  CHECK(b->AddDownFlow(c, 0, 0));
  CHECK(!c->AddDownFlow(a, 0, 0));
  b->RemoveDownFlow(c);
  a->RemoveDownFlow(b);
  for (int pass = 0; pass < 16; ++pass) {
    bool ab = false, ba = false;
    std::thread first([&] { ab = a->AddDownFlow(b, 0, 0); });
    std::thread second([&] { ba = b->AddDownFlow(a, 0, 0); });
    first.join();
    second.join();
    CHECK(ab != ba);
    a->RemoveDownFlow(b);
    b->RemoveDownFlow(a);
  }
  CHECK(a.use_count() == 1 && b.use_count() == 1 && c.use_count() == 1);
}

static void TestSlotGrowth() {
  Routes routes;
  routes.AddRoute(1);
  auto sink = std::make_shared<Queue>(InputMode::BLOCKING);
  sink->Resume();
  CHECK(routes.AddDownFlow(sink, 1, 0));
  routes.AddRoute(7, Model::ASYNCATOMIC);
  routes.WaitTicks(1);
  for (int i = 8; i <= 256; i *= 2)
    routes.AddRoute(i);
  routes.WaitTicks(3);
  CHECK(routes.AddDownFlow(sink, 256, 0));
  for (int slot : {1, 256}) {
    auto packet = std::make_shared<MediaBuffer>();
    packet->SetUSTimeStamp(slot);
    routes.SendInput(packet, slot);
  }
  sink->CheckLast(256);
}

static void TestSlotOrder() {
  Routes routes;
  SlotMap map;
  map.thread_model = Model::ASYNCCOMMON;
  map.input_slots = {3, 0};
  map.input_maxcachenum = {2, 5};
  map.fetch_block = {false, true};
  map.output_slots = {4, 1};
  map.hold_input = {HoldInputMode::HOLD_INPUT, HoldInputMode::NONE};
  map.process = [](Flow *flow, MediaBufferVector &in) {
    auto *sender = static_cast<Routes *>(flow);
    CHECK(in.size() == 2);
    for (size_t i = 0; i < in.size(); ++i)
      if (in[i]) {
        CHECK(in[i]->GetUSTimeStamp() == (i ? 2 : 1));
        CHECK(sender->SetOutput(in[i], 1));
      }
    return true;
  };
  SlotMap original = map;
  CHECK(routes.Install(map));
  CHECK(map.input_slots == original.input_slots);
  CHECK(map.output_slots == original.output_slots);
  CHECK(!routes.Install(map));
  map.input_slots = {8, 6, 8};
  map.input_maxcachenum.resize(3);
  map.output_slots = {9};
  CHECK(!routes.Install(map));
  CHECK(map.input_slots == std::vector<int>({8, 6, 8}));
  map.input_slots = {8};
  map.output_slots = {9, 6, 9};
  CHECK(!routes.Install(map));
  CHECK(map.output_slots == std::vector<int>({9, 6, 9}));
  map.output_slots = {6};
  for (int slot : {-1, INT_MAX}) {
    map.input_slots = {slot};
    CHECK(!routes.Install(map));
  }
  map.input_slots.clear();
  CHECK(!routes.Install(map));
  routes.AddRoute(31);
  routes.CheckSettings();
  auto sink = std::make_shared<Queue>(InputMode::BLOCKING);
  sink->Resume();
  CHECK(routes.AddDownFlow(sink, 1, 0));
  auto first = std::make_shared<MediaBuffer>();
  auto second = std::make_shared<MediaBuffer>();
  first->SetUSTimeStamp(1);
  second->SetUSTimeStamp(2);
  routes.SendInput(first, 3);
  sink->WaitFor(1);
  routes.SendInput(second, 0);
  sink->CheckLast(2);
  Routes large;
  original.input_maxcachenum = {INT_MAX, INT_MAX};
  CHECK(large.Install(original));
  unsigned total, used;
  CHECK(!large.GetCachedBufferNum(total, used) && !used && total == UINT_MAX);
}

static void TestSlotParameters() {
  SlotMap slots;
  int limit = 3;
  std::map<std::string, std::string> args;
  args[KEY_FPS] = "30000/1001";
  args[KEY_INPUT_CACHE_NUM] = "4";
  ParseParamToSlotMap(args, slots, limit);
  CHECK(args.size() == 2);
  CHECK(limit == 4 && slots.interval > 33.36f && slots.interval < 33.37f);
  args[KEY_FPS] = "12.5";
  args[KEY_INPUT_CACHE_NUM] = "0";
  ParseParamToSlotMap(args, slots, limit);
  CHECK(limit == 0 && slots.interval == 80);
  for (auto value : {"bad", "1/0", "nan", "40fps", "-3", "1e300", "1e-300"}) {
    args[KEY_FPS] = args[KEY_INPUT_CACHE_NUM] = value;
    ParseParamToSlotMap(args, slots, limit);
    CHECK(limit == 0 && slots.interval == 80);
  }
}

static void TestSharedParameters() {
  CHECK(GetModelByString(KEY_ASYNCCOMMON) == Model::ASYNCCOMMON);
  CHECK(GetModelByString(KEY_ASYNCATOMIC) == Model::ASYNCATOMIC);
  CHECK(GetModelByString(KEY_SYNC) == Model::SYNC);
  CHECK(GetModelByString("?") == Model::NONE);
  CHECK(GetInputModelByString(KEY_BLOCKING) == InputMode::BLOCKING);
  CHECK(GetInputModelByString(KEY_DROPFRONT) == InputMode::DROPFRONT);
  CHECK(GetInputModelByString(KEY_DROPCURRENT) == InputMode::DROPCURRENT);
  CHECK(GetInputModelByString("?") == InputMode::NONE);
  std::map<std::string, std::string> sparse = {{KEY_FPS, "25"}};
  std::map<std::string, std::string> full = {
      {KEY_INPUTDATATYPE, "image:nv12"}, {KEY_OUTPUTDATATYPE, "video:h264"},
      {KEK_THREAD_SYNC_MODEL, KEY_SYNC}, {KEK_INPUT_MODEL, KEY_DROPFRONT}};
  std::vector<std::thread> threads;
  for (int i = 0; i < 6; ++i)
    threads.emplace_back([&] {
      for (int j = 0; j < 300; ++j) {
        int limit = 4;
        SlotMap slot;
        ParseParamToSlotMap(sparse, slot, limit);
        CHECK(limit == 4 && slot.interval == 40 && slot.thread_model == Model::NONE);
        ParseParamToSlotMap(full, slot, limit);
        CHECK(slot.thread_model == Model::SYNC && slot.mode_when_full == InputMode::DROPFRONT);
        CHECK(gen_datatype_rule(sparse).empty());
        CHECK(gen_datatype_rule(full) ==
              "input_data_type=image:nv12\noutput_data_type=video:h264\n");
      }
    });
  for (auto &t : threads)
    t.join();
  CHECK(sparse.size() == 1 && full.size() == 4);
}

static void TestOutputOwnership() {
  std::shared_ptr<MediaBuffer> output;
  MediaBufferVector inputs;
  CHECK(!FlowOutputHoldInput(output, inputs));
  CHECK(!FlowOutputInheritFromInput(output, inputs));
  CHECK(!(void_transaction<0, 0>(nullptr, inputs)));
  Flow empty;
  CHECK(!(void_transaction<0, 0>(&empty, inputs)));
  output = std::make_shared<MediaBuffer>();
  std::weak_ptr<MediaBuffer> observer = output;
  auto input = std::make_shared<MediaBuffer>();
  auto payload = std::make_shared<int>(17);
  input->SetRelatedSPtr(payload);
  input->SetRelatedSPtr(output);
  input->SetRelatedSPtr(std::shared_ptr<void>(output, payload.get()));
  inputs = {nullptr, input, output};
  CHECK(FlowOutputInheritFromInput(output, inputs) == 1);
  CHECK(output->GetRelatedSPtrs().size() == 1 &&
        output->GetRelatedSPtrs().front() == payload);
  input->GetRelatedSPtrs().clear();
  CHECK(FlowOutputHoldInput(output, inputs) == inputs.size());
  CHECK(output->GetRelatedSPtrs().at(1) == input);
  inputs.clear();
  output.reset();
  CHECK(observer.expired());
}

namespace easymedia {
class QueueFilter : public Filter {
public:
  explicit QueueFilter(const char *) {}
  static const char *GetFilterName() { return "test-queue"; }
  int SendInput(std::shared_ptr<MediaBuffer> input) override {
    if (!input)
      return 0;
    if (input->GetUSTimeStamp() == 5)
      return -EAGAIN; // No progress possible.
    if (!retry) {
      retry = true;
      auto prev = MediaBuffer::Alloc(1);
      CHECK(prev);
      prev->SetUSTimeStamp(input->GetUSTimeStamp() - 1);
      ready.push_back(prev);
      return -EAGAIN;
    }
    retry = false;
    ready.push_back(input);
    ready.push_back(input);
    return 0;
  }
  std::shared_ptr<MediaBuffer> FetchOutput() override {
    if (ready.empty())
      return nullptr;
    auto next = ready.front();
    ready.pop_front();
    return next;
  }

private:
  bool retry = false;
  std::list<std::shared_ptr<MediaBuffer>> ready;
};
DEFINE_COMMON_FILTER_FACTORY(QueueFilter)
const char *FACTORY(QueueFilter)::ExpectedInputDataType() { return ""; }
const char *FACTORY(QueueFilter)::OutPutDataType() { return ""; }
} // namespace easymedia

static void TestFilterRetry() {
  auto args = JoinFlowParam("name=test-queue\n", 1, std::string("test=1\n"));
  auto flow = FlowReflector::Create<Flow>("filter", args.c_str());
  CHECK(flow);
  std::vector<int64_t> output;
  flow->SetOutputCallBack(&output, [](void *ctx, std::shared_ptr<MediaBuffer> mb) {
    static_cast<std::vector<int64_t> *>(ctx)->push_back(mb->GetUSTimeStamp());
  });
  for (int id : {2, 5, 7}) {
    auto frame = MediaBuffer::Alloc(1);
    CHECK(frame);
    frame->SetUSTimeStamp(id);
    flow->SendInput(frame, 0);
  }
  CHECK(output == std::vector<int64_t>({1, 2, 2, 6, 7, 7}));
}

int main() {
  TestFilterRetry();
  TestSlotOrder();
  TestSlotGrowth();
  TestSlotParameters();
  TestSharedParameters();
  TestOutputOwnership();
  TestFullQueue(InputMode::BLOCKING);
  TestFullQueue(InputMode::DROPFRONT);
  TestFullQueue(InputMode::DROPCURRENT);
  TestConcurrency();
  TestConnections();
  TestCycles();
  TestBufferRelease();
  // Shutdown must interrupt the 60 s period before the 30 s CTest timeout.
  Timer timer;
  timer.WaitForStart();
}
