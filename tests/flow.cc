#include "buffer.h"
#include "check.h"
#include "flow.h"
#include "key_string.h"

#include <chrono>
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

static void TestSlotParameters() {
  SlotMap slots;
  int limit = 3;
  std::map<std::string, std::string> args;
  args[KEY_FPS] = "30000/1001";
  args[KEY_INPUT_CACHE_NUM] = "4";
  ParseParamToSlotMap(args, slots, limit);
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

int main() {
  TestSlotParameters();
  TestFullQueue(InputMode::BLOCKING);
  TestFullQueue(InputMode::DROPFRONT);
  TestFullQueue(InputMode::DROPCURRENT);
  TestConcurrency();
  TestConnections();
  TestBufferRelease();
  // Shutdown must interrupt the 60 s period before the 30 s CTest timeout.
  Timer timer;
  timer.WaitForStart();
}
