#include "check.h"
#include "flow.h"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

using namespace easymedia;

static void Payload() {
  EventParam a(1, 2);
  CHECK(!a.GetParamsSize() && !a.GetParams());
  CHECK(a.SetParams(nullptr, 1) < 0);
  auto data = static_cast<int *>(malloc(sizeof(int)));
  CHECK(data);
  *data = 42;
  CHECK(!a.SetParams(data, sizeof(*data)));
  CHECK(!a.SetParams(data, sizeof(*data)));
  EventParam b(a);
  EventParam c(3);
  c = b;
  CHECK(!a.SetParams(nullptr, 0));
  CHECK(b.GetParams() != c.GetParams());
  CHECK(*static_cast<int *>(b.GetParams()) == 42);
  CHECK(*static_cast<int *>(c.GetParams()) == 42);
  CHECK(c.GetId() == 1 && c.GetParam() == 2);
}

class Events : public Flow {
public:
  std::promise<void> start, ready, done;
  std::atomic<int> calls{0};
};

static void Queued() {
  auto flow = std::make_shared<Events>();
  flow->RegisterEventHandler(flow, [](std::shared_ptr<Flow> source, bool &loop) {
    auto state = std::static_pointer_cast<Events>(source);
    state->start.get_future().wait();
    for (int id : {3, 2, 1}) {
      source->EventHookWait();
      auto msg = source->GetEventMessage();
      CHECK(loop && msg && msg->GetSender() == source.get());
      CHECK(msg->GetEventParam()->GetId() == id);
      if (id == 1)
        CHECK(msg->GetEventParam()->GetParam() == 55);
    }
    CHECK(!source->GetEventMessage());
    state->ready.set_value();
    while (loop)
      source->EventHookWait();
    state->done.set_value();
    return 0;
  });
  flow->NotifyToEventHandler(1);
  flow->NotifyToEventHandler(2);
  flow->NotifyToEventHandler(std::make_shared<EventParam>(1, 55),
                             MESSAGE_TYPE_UNIQUE);
  flow->NotifyToEventHandler(3, MESSAGE_TYPE_LIFO);
  flow->start.set_value();
  CHECK(flow->ready.get_future().wait_for(std::chrono::seconds(5)) ==
        std::future_status::ready);
  flow->UnRegisterEventHandler();
  flow->done.get_future().get();
  flow->UnRegisterEventHandler();
}

static void SelfRemoval() {
  auto source = std::make_shared<Events>();
  source->RegisterEventHandler(source, [](std::shared_ptr<Flow> flow, bool &loop) {
    flow->EventHookWait();
    CHECK(flow->GetEventMessage());
    flow->UnRegisterEventHandler();
    CHECK(!loop);
    std::static_pointer_cast<Events>(flow)->done.set_value();
    return 0;
  });
  source->NotifyToEventHandler(1);
  CHECK(source->done.get_future().wait_for(std::chrono::seconds(5)) ==
        std::future_status::ready);
  CHECK(!source->GetEventMessage());
}

static int Receive(std::shared_ptr<Flow> flow, bool &loop) {
  while (loop) {
    flow->EventHookWait();
    if (flow->GetEventMessage())
      ++std::static_pointer_cast<Events>(flow)->calls;
  }
  return 0;
}

static void ReplaceDuringDelivery() {
  auto flow = std::make_shared<Events>();
  flow->RegisterEventHandler(flow, Receive);
  std::atomic<bool> stop{false};
  std::thread sender([&] {
    while (!stop) {
      flow->NotifyToEventHandler(1, MESSAGE_TYPE_UNIQUE);
      std::this_thread::yield();
    }
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!flow->calls) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
  for (int i = 0; i < 32; ++i) {
    if (i % 2)
      flow->UnRegisterEventHandler();
    flow->RegisterEventHandler(flow, Receive);
  }
  flow->UnRegisterEventHandler();
  stop = true;
  sender.join();
  CHECK(flow.use_count() == 1);
}

#ifdef TEST_EVENT_HANDLER
struct Direct : Events {
  EventHandler handler;
};

static int Replacement(std::shared_ptr<Flow> source, bool &) {
  auto state = std::static_pointer_cast<Direct>(source);
  state->start.get_future().wait();
  auto msg = state->handler.GetEventMessage();
  CHECK(msg && msg->GetEventParam()->GetId() == 7);
  state->done.set_value();
  return 0;
}

static void ReplaceFromWorker() {
  auto state = std::make_shared<Direct>();
  state->handler.RegisterEventHook(state, [](std::shared_ptr<Flow> source,
                                             bool &loop) {
    auto active = std::static_pointer_cast<Direct>(source);
    auto &handler = active->handler;
    handler.RegisterEventHook(source, Replacement);
    CHECK(!loop);
    handler.NotifyToEventHandler(std::make_shared<EventMessage>(
        active.get(), std::make_shared<EventParam>(7)));
    CHECK(!handler.GetEventMessage());
    handler.UnRegisterEventHook();
    active->start.set_value();
    return 0;
  });
  CHECK(state->done.get_future().wait_for(std::chrono::seconds(5)) ==
        std::future_status::ready);
  state->handler.UnRegisterEventHook();
}
#endif

static void DispatchDuringReplacement() {
  auto flow = std::make_shared<Events>();
  std::atomic<int> calls{0};
  auto one = [](void *p, void *data) {
    CHECK(*static_cast<int *>(p) == 1);
    ++*static_cast<std::atomic<int> *>(data);
  };
  auto two = [](void *p, void *data) {
    CHECK(*static_cast<int *>(p) == 2);
    ++*static_cast<std::atomic<int> *>(data);
  };
  flow->SetOwnedEventCallBack(std::make_shared<int>(1), one);
  std::thread sender([&] {
    for (int i = 0; i < 2000; ++i)
      flow->DispatchEvent(&calls);
  });
  for (int i = 0; i < 1000; ++i) {
    flow->SetOwnedEventCallBack(std::make_shared<int>(2), two);
    flow->SetOwnedEventCallBack(std::make_shared<int>(1), one);
  }
  sender.join();
  CHECK(calls == 2000);
  flow->SetOwnedEventCallBack(std::make_shared<int>(3), [](void *p, void *data) {
    static_cast<Flow *>(data)->SetEventCallBack(nullptr, nullptr);
    CHECK(*static_cast<int *>(p) == 3);
  });
  flow->DispatchEvent(static_cast<Flow *>(flow.get()));
  flow->DispatchEvent(&calls);
  CHECK(calls == 2000);
}

int main() {
  DispatchDuringReplacement();
#ifdef TEST_EVENT_HANDLER
  ReplaceFromWorker();
#endif
  Payload();
  Queued();
  SelfRemoval();
  ReplaceDuringDelivery();
}
