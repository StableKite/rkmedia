// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flow.h"
#include "flow_connection.h"

#include <algorithm>
#include <assert.h>
#include <climits>
#include <cmath>
#include <sstream>
#include <unordered_set>
#include "platform.h"

#include "buffer.h"
#include "key_string.h"
#include "parse_number.h"
#include "utils.h"

namespace easymedia {

class FlowCoroutine {
public:
  FlowCoroutine(Flow *f, Model sync_model, FunctionProcess func, float inter);
  ~FlowCoroutine();

  void Bind(std::vector<int> &in, std::vector<int> &out);
  bool Start();
  void RunOnce();
  bool IsProcessing();
  void PauseTimer(std::vector<std::unique_lock<std::mutex>> &locks) {
    if (model == Model::ASYNCATOMIC)
      locks.emplace_back(timer_mutex);
  }

private:
  void WhileRun();
  void WhileRunSleep();
  void SyncFetchInput(MediaBufferVector &in);
  void ASyncFetchInputCommon(MediaBufferVector &in);
  void ASyncFetchInputAtomic(MediaBufferVector &in);

  void SendNullBufferDown(Flow::FlowMap &fm, const MediaBufferVector &in,
                          std::list<Flow::FlowInputMap> &flows);
  void SendBufferDown(Flow::FlowMap &fm, const MediaBufferVector &in,
                      std::list<Flow::FlowInputMap> &flows, bool process_ret);
  void SendBufferDownFromDeque(Flow::FlowMap &fm, const MediaBufferVector &in,
                               std::list<Flow::FlowInputMap> &flows,
                               bool process_ret);
  size_t OutputHoldRelated(Flow::FlowMap &fm,
                           std::shared_ptr<MediaBuffer> &out_buffer,
                           const MediaBufferVector &input_vector);

  Flow *flow;
  Model model;
  float interval;
  std::vector<int> in_slots;
  std::vector<int> out_slots;
  std::thread *th;
  FunctionProcess th_run;
  std::atomic<bool> is_processing;
  std::mutex timer_mutex;

  MediaBufferVector in_vector;
  decltype(&FlowCoroutine::SyncFetchInput) fetch_input_func;
  decltype(&FlowCoroutine::SendBufferDown) send_down_func;

public:
  void SetMarkName(std::string s) { name = s; }
  void SetExpectProcessTime(int time) { expect_process_time = time; }

  std::string name;
  int expect_process_time; // ms
};

FlowCoroutine::FlowCoroutine(Flow *f, Model sync_model, FunctionProcess func,
                             float inter)
    : flow(f), model(sync_model), interval(inter), th(nullptr), th_run(func),
      is_processing(false), expect_process_time(0) {}

FlowCoroutine::~FlowCoroutine() {
  if (th) {
    th->join();
    delete th;
  }
  RKMEDIA_LOGI("%s quit\n", name.c_str());
}

void FlowCoroutine::Bind(std::vector<int> &in, std::vector<int> &out) {
  assert(in_slots.size() == 0 && out_slots.size() == 0 &&
         "flow coroutine binded");
  in_slots = in;
  out_slots = out;
}

bool FlowCoroutine::Start() {
  bool need_thread = false;
  auto func = &FlowCoroutine::WhileRun;
  switch (model) {
  case Model::ASYNCCOMMON:
    need_thread = true;
    fetch_input_func = &FlowCoroutine::ASyncFetchInputCommon;
    send_down_func = &FlowCoroutine::SendBufferDownFromDeque;
    break;
  case Model::ASYNCATOMIC:
    need_thread = true;
    fetch_input_func = &FlowCoroutine::ASyncFetchInputAtomic;
    send_down_func = &FlowCoroutine::SendBufferDown;
    func = &FlowCoroutine::WhileRunSleep;
    break;
  case Model::SYNC:
    fetch_input_func = &FlowCoroutine::SyncFetchInput;
    send_down_func = &FlowCoroutine::SendBufferDownFromDeque;
    break;
  default:
    RKMEDIA_LOGI("invalid model %d\n", (int)model);
    return false;
  }
  in_vector.resize(in_slots.size());
  if (need_thread) {
    try {
      th = new std::thread(func, this);
    } catch (const std::system_error &error) {
      errno = error.code().value();
      return false;
    }
  }
  return true;
}

#ifndef NDEBUG
static void check_consume_time(const char *name, int expect, int exactly) {
  if (exactly > expect) {
    RKMEDIA_LOGI("%s, expect consume %d ms, however %d ms\n", name, expect,
                 exactly);
  }
}
#endif

void FlowCoroutine::RunOnce() {
  bool ret = true;
  (this->*fetch_input_func)(in_vector);
  if (!flow->enable) {
    for (auto &buffer : in_vector)
      buffer.reset();
    is_processing = false;
    return;
  }
  is_processing = true;

#ifdef RKMEDIA_TIMESTAMP_DEBUG
  for (unsigned int i = 0; i < in_vector.size(); i++) {
    if (in_vector[i]) {
      std::string node_name = std::string(flow->GetFlowTag()) + ":FetchInput";
      in_vector[i]->TimeStampRecord(node_name, gettimeofday());
    }
  }
#endif // RKMEDIA_TIMESTAMP_DEBUG

  if (flow->GetRunTimesRemaining()) {
#ifndef NDEBUG
    {
      AutoDuration ad;
#endif
      ret = (*th_run)(flow, in_vector);
#ifndef NDEBUG
      if (expect_process_time > 0)
        check_consume_time(name.c_str(), expect_process_time,
                           (int)(ad.Get() / 1000));
    }
#endif // DEBUG
  } else {
    // A run limit can discard a recorder's queued stop marker.
    AutoLockMutex guard(flow->cond_mtx);
    flow->cond_mtx.notify();
  }

  for (int idx : out_slots) {
    auto &fm = flow->downflowmap[idx];
    std::list<Flow::FlowInputMap> flows;
    fm.list_mtx.read_lock();
    flows = fm.flows;
    fm.list_mtx.unlock();
    (this->*send_down_func)(fm, in_vector, flows, ret);
  }
  for (auto &buffer : in_vector)
    buffer.reset();

  is_processing = false;
}

void FlowCoroutine::WhileRun() {
  SetWorkerName(this->name.c_str());
  RKMEDIA_LOGD("flow-name %s\n", this->name.c_str());
  while (!flow->quit && flow->enable)
    RunOnce();
}

void FlowCoroutine::WhileRunSleep() {
  using namespace std::chrono;
  const auto period = duration_cast<steady_clock::duration>(
      duration<double, std::milli>(interval));
  auto next = steady_clock::now();
  SetWorkerName(this->name.c_str());
  RKMEDIA_LOGD("flow-name %s\n", this->name.c_str());

  while (flow->enable) {
    {
      std::lock_guard<std::mutex> guard(timer_mutex);
      RunOnce();
    }
    next += period;
    AutoLockMutex guard(flow->cond_mtx);
    flow->cond_mtx.wait_until(next, [this] { return !flow->enable; });
  }
}

void FlowCoroutine::SyncFetchInput(MediaBufferVector &in) {
  int i = 0;
  for (int idx : in_slots) {
    auto &buffer = flow->v_input[idx].cached_buffer;
    in[i++] = buffer;
    buffer.reset();
  }
}

void FlowCoroutine::ASyncFetchInputCommon(MediaBufferVector &in) {
  // The condition and every queue it observes share one lock. A producer
  // waiting for space must also wake on clear, disable and shutdown.
  AutoLockMutex guard(flow->cond_mtx);
  auto has_input = [this](int idx) {
    return !flow->v_input[idx].cached_buffers.empty();
  };
  while (flow->enable && !flow->quit &&
         !std::any_of(in_slots.begin(), in_slots.end(), has_input))
    flow->cond_mtx.wait();
  if (!flow->enable || flow->quit)
    return;

  bool wake_producer = false;
  is_processing = true;
  for (size_t i = 0; i < in_slots.size(); ++i) {
    auto &input = flow->v_input[in_slots[i]];
    auto &queue = input.cached_buffers;
    if (queue.empty())
      continue;
    if (input.mode_when_full == InputMode::BLOCKING && input.max_cache_num > 0 &&
        queue.size() == static_cast<size_t>(input.max_cache_num))
      wake_producer = true;
    in[i] = std::move(queue.front());
    queue.pop_front();
  }
  if (wake_producer)
    flow->cond_mtx.notify();
}

void FlowCoroutine::ASyncFetchInputAtomic(MediaBufferVector &in) {
  int i = 0;
  for (int idx : in_slots) {
    std::shared_ptr<MediaBuffer> buffer;
    auto &input = flow->v_input[idx];
    input.spin_mtx.lock();
    buffer = input.cached_buffer;
    input.spin_mtx.unlock();
    in[i++] = buffer;
  }
}

void FlowCoroutine::SendNullBufferDown(Flow::FlowMap &fm,
                                       const MediaBufferVector &in,
                                       std::list<Flow::FlowInputMap> &flows) {
  std::shared_ptr<MediaBuffer> nullbuffer;
  if (fm.hold_input != HoldInputMode::NONE) {
    auto empty_result = std::make_shared<easymedia::MediaBuffer>();
    if (empty_result && OutputHoldRelated(fm, empty_result, in) > 0)
      nullbuffer = empty_result;
  }
  for (auto &f : flows)
    f.flow->SendInput(nullbuffer, f.index_of_in);
}

void FlowCoroutine::SendBufferDown(Flow::FlowMap &fm,
                                   const MediaBufferVector &in,
                                   std::list<Flow::FlowInputMap> &flows,
                                   bool process_ret) {
  if (!process_ret) {
    fm.cached_buffer.reset();
    SendNullBufferDown(fm, in, flows);
    return;
  }
  OutputHoldRelated(fm, fm.cached_buffer, in);
  // send to sync flow first
  for (auto &f : flows) {
    auto &input = f.flow->v_input[f.index_of_in];
    if (input.thread_model == Model::SYNC) {
      f.flow->SendInput(fm.cached_buffer, f.index_of_in);
    }
  }
  for (auto &f : flows) {
    auto &input = f.flow->v_input[f.index_of_in];
    if (input.thread_model != Model::SYNC) {
      f.flow->SendInput(fm.cached_buffer, f.index_of_in);
    }
  }

  fm.cached_buffer.reset();
}

void FlowCoroutine::SendBufferDownFromDeque(
    Flow::FlowMap &fm, const MediaBufferVector &in,
    std::list<Flow::FlowInputMap> &flows, bool process_ret) {
  if (!process_ret) {
    fm.cached_buffers.clear();
    SendNullBufferDown(fm, in, flows);
    return;
  }
  if (fm.cached_buffers.empty()) {
    // Keep the historical empty synchronous notification for filters that
    // consume an input without setting an output.
    if (model == Model::SYNC)
      SendBufferDown(fm, in, flows, true);
    return;
  }
  for (auto &buffer : fm.cached_buffers) {
    OutputHoldRelated(fm, buffer, in);
    for (auto &f : flows) {
      auto &input = f.flow->v_input[f.index_of_in];
      if (input.thread_model == Model::SYNC)
        f.flow->SendInput(buffer, f.index_of_in);
    }
    for (auto &f : flows) {
      auto &input = f.flow->v_input[f.index_of_in];
      if (input.thread_model != Model::SYNC)
        f.flow->SendInput(buffer, f.index_of_in);
    }
  }
  fm.cached_buffers.clear();
}

size_t
FlowCoroutine::OutputHoldRelated(Flow::FlowMap &fm,
                                 std::shared_ptr<MediaBuffer> &out_buffer,
                                 const MediaBufferVector &input_vector) {
  if (!out_buffer)
    return 0;
  if (fm.hold_input == HoldInputMode::HOLD_INPUT)
    return FlowOutputHoldInput(out_buffer, input_vector);
  else if (fm.hold_input == HoldInputMode::INHERIT_FORM_INPUT)
    return FlowOutputInheritFromInput(out_buffer, input_vector);
  return 0;
}

bool FlowCoroutine::IsProcessing() { return is_processing; }

DEFINE_REFLECTOR(Flow)
DEFINE_FACTORY_COMMON_PARSE(Flow)
DEFINE_PART_FINAL_EXPOSE_PRODUCT(Flow, Flow)

const FunctionProcess Flow::void_transaction00 = void_transaction<0, 0>;

struct Flow::EventSlot {
  std::shared_ptr<EventHandler> handler;
  std::shared_ptr<void> callback_owner;
  unsigned active_outputs = 0;
};

Flow::Flow()
    : out_slot_num(0), input_slot_num(0), down_flow_num(0),
      waite_down_flow(true), event_handler2_(nullptr), event_callback_(nullptr),
      fps_in(-1), fps_out(-1), fps_cnt(-1), enable(true), quit(false),
      event_handler_(nullptr), link_video_handler_(nullptr),
      link_audio_handler_(nullptr), link_capture_handler_(nullptr),
      play_video_handler_(nullptr),
      play_audio_handler_(nullptr), user_handler_(nullptr),
      user_callback_(nullptr), out_handler_(nullptr), out_callback_(nullptr),
      run_times(-1) {}

Flow::~Flow() {
  StopAllThread();
  UnRegisterEventHandler();
}

void Flow::SetDisable() {
  AutoLockMutex guard(cond_mtx);
  enable = false;
  cond_mtx.notify();
  if (source_start_cond_mtx) {
    AutoLockMutex source_guard(*source_start_cond_mtx);
    source_start_cond_mtx->notify();
  }
}

void Flow::SetEventCallBack(CallBackHandler handler, EventCallBack callback) {
  std::shared_ptr<void> retired;
  AutoLockMutex guard(cond_mtx);
  if (event_handler_)
    retired.swap(event_handler_->callback_owner);
  event_handler2_ = handler;
  event_callback_ = callback;
}

void Flow::SetOwnedEventCallBack(std::shared_ptr<void> owner,
                                 EventCallBack callback) {
  AutoLockMutex guard(cond_mtx);
  if (!event_handler_)
    event_handler_.reset(new EventSlot);
  event_handler2_ = owner.get();
  event_callback_ = callback;
  owner.swap(event_handler_->callback_owner);
}

void Flow::DispatchEvent(void *data, int id, size_t size) {
  if (!data || size > INT_MAX)
    return;
  CallBackHandler handler;
  EventCallBack callback;
  std::shared_ptr<EventHandler> queue;
  std::shared_ptr<void> retained;
  {
    AutoLockMutex guard(cond_mtx);
    handler = event_handler2_;
    callback = event_callback_;
    if (event_handler_) {
      retained = event_handler_->callback_owner;
      if (size)
        queue = event_handler_->handler;
    }
  }
  if (queue) {
    auto param = std::make_shared<EventParam>(id);
    if (auto copy = malloc(size)) {
      memcpy(copy, data, size);
      param->SetParams(copy, static_cast<int>(size));
      queue->NotifyToEventHandler(std::make_shared<EventMessage>(this, param));
    } else {
      LOG_NO_MEMORY();
    }
  }
  if (callback)
    callback(handler, data);
}

void Flow::SetOutputCallBack(CallBackHandler handler, OutputCallBack callback) {
  AutoLockMutex guard(cond_mtx);
  if (callback && !event_handler_)
    event_handler_.reset(new EventSlot);
  out_handler_ = handler;
  out_callback_ = callback;
}

void FlowConnection::DisconnectOutput(Flow &flow) {
  // A downstream snapshot can retain the flow after unbind. Waiting for
  // destruction alone cannot protect a channel that is subsequently reused.
  AutoLockMutex guard(flow.cond_mtx);
  flow.out_callback_ = nullptr;
  flow.out_handler_ = nullptr;
  while (flow.event_handler_ && flow.event_handler_->active_outputs)
    flow.cond_mtx.wait();
}

int Flow::SetInputFpsControl(int in, int out) {
  if (!in || (out > in)) {
    RKMEDIA_LOGE("Flow:%s: invalid fps(%d --> %d)\n",
                 GetFlowTag(), in, out);
    return -1;
  }

  if ((in < 0) || (out < 0)) {
    in = -1;
    out = -1;
  }

  AutoLockMutex guard(cond_mtx);
  fps_in = in;
  fps_out = out;
  // reset fps cnt for new fps cfg.
  fps_cnt = -1;
  return 0;
}

int Flow::GetInputFpsControl(int &in, int &out) {
  AutoLockMutex guard(cond_mtx);
  in = fps_in;
  out = fps_out;
  return 0;
}

void Flow::StopAllThread() {
  // Joining a worker may require cond_mtx or a callback to query the queue.
  decltype(coroutines) stopping;
  AutoLockMutex guard(cond_mtx);
  enable = false;
  quit = true;
  stopping.swap(coroutines);
  cond_mtx.notify();
}

bool Flow::IsAllBuffEmpty() {
  unsigned int total, used;
  GetCachedBufferNum(total, used);
  return used == 0;
}

int Flow::GetCachedBufferNum(unsigned int &total, unsigned int &used) {
  AutoLockMutex guard(cond_mtx);
  uint64_t capacity = 0, occupied = 0;
  for (auto &input : v_input) {
    if (!input.valid)
      continue;
    if (input.thread_model == Model::ASYNCCOMMON) {
      occupied += input.cached_buffers.size();
      capacity += input.max_cache_num > 0 ? input.max_cache_num
                                          : input.cached_buffers.size();
    } else if (input.thread_model == Model::ASYNCATOMIC) {
      AutoLockMutex lock(input.spin_mtx);
      occupied += input.cached_buffer ? 1 : 0;
      ++capacity;
    }
    ++capacity;
  }
  for (auto &worker : coroutines)
    if (worker->IsProcessing())
      ++occupied;
  total = static_cast<unsigned>(
      std::min<uint64_t>(UINT_MAX, (std::max)(capacity, occupied)));
  used = static_cast<unsigned>(std::min<uint64_t>(UINT_MAX, occupied));
  return 0;
}

void Flow::ClearCachedBuffers() {
  // Retire references after unlocking. A buffer deleter may call back into
  // the flow, and input submitted after this call must never be discarded.
  std::vector<std::deque<std::shared_ptr<MediaBuffer>>> retired(v_input.size());
  AutoLockMutex guard(cond_mtx);
  for (size_t i = 0; i < v_input.size(); ++i) {
    auto &input = v_input[i];
    if (!input.valid)
      continue;
    if (input.thread_model == Model::ASYNCCOMMON) {
      retired[i].swap(input.cached_buffers);
    } else if (input.thread_model == Model::ASYNCATOMIC) {
      AutoLockMutex lock(input.spin_mtx);
      retired[i].push_back(std::move(input.cached_buffer));
    }
  }
  cond_mtx.notify();
}

void Flow::StartStream() {
  if (!source_start_cond_mtx)
    return;
  source_start_cond_mtx->lock();
  waite_down_flow = false;
  source_start_cond_mtx->notify();
  source_start_cond_mtx->unlock();
}

int Flow::SetRunTimes(int _run_times) {
  run_times = _run_times;
  RKMEDIA_LOGD("Flow:%s set run_times to %d\n", flow_tag.c_str(), _run_times);
  return _run_times;
}

int Flow::GetRunTimesRemaining() {
  int remaining_value = run_times;

  while (remaining_value > 0 &&
         !run_times.compare_exchange_weak(remaining_value, remaining_value - 1)) {
  }

  return remaining_value;
}

void Flow::DumpBase(std::string &dump_info) {
  static const char *models[] = {"NONE", "ASYNCCOMMON", "ASYNCATOMIC", "SYNC"};
  static const char *modes[] = {"NONE", "BLOCKING", "DROPFRONT", "DROPCURRENT"};
  std::ostringstream dump;
  dump << "#Dump Flow(" << GetFlowTag() << ") base info:\r\n"
       << "  InSlotNum: " << input_slot_num << "\r\n"
       << "  OutSlotNum: " << out_slot_num << "\r\n";
  {
    AutoLockMutex guard(cond_mtx);
    for (size_t i = 0; i < v_input.size(); ++i) {
      auto &input = v_input[i];
      dump << "  ->Input[" << i << "] info:\r\n"
           << "    Valid: " << (input.valid ? "True" : "False") << "\r\n";
      if (!input.valid)
        continue;
      dump << "    ThreadMode: " << models[static_cast<int>(input.thread_model)]
           << "\r\n    InputMode: " << modes[static_cast<int>(input.mode_when_full)]
           << "\r\n    BufferCnt: current:" << input.cached_buffers.size()
           << ", max:" << input.max_cache_num << "\r\n";
    }
  }
  for (size_t i = 0; i < downflowmap.size(); ++i) {
    auto &fm = downflowmap[i];
    AutoLockMutex guard(fm.list_mtx);
    dump << "  ->FlowMap[" << i << "] info:\r\n"
         << "    Valid: " << (fm.valid ? "True" : "False")
         << "\r\n    NextFlow: ";
    for (auto &next : fm.flows)
      dump << next.flow->GetFlowTag() << " ";
    dump << "\r\n";
  }
  dump_info = dump.str();
}

// Slot order also indexes the cache limits, fetch flags and hold modes.
static bool check_slots(std::vector<int> slots, const char *debugstr) {
  if (slots.empty())
    return true;
  std::sort(slots.begin(), slots.end());
  if (slots.front() < 0 || slots.back() == INT_MAX)
    return false;
  auto duplicate = std::adjacent_find(slots.begin(), slots.end());
  if (duplicate != slots.end()) {
    RKMEDIA_LOGI("%s slot duplicate: %d\n", debugstr, *duplicate);
    return false;
  }
  return true;
}

Flow::FlowMap::FlowMap(FlowMap &&fm) : FlowMap() {
  if (fm.valid) {
    valid = true;
    hold_input = fm.hold_input;
    set_output_behavior = fm.set_output_behavior;
    flows.swap(fm.flows);
    cached_buffers.swap(fm.cached_buffers);
    cached_buffer.swap(fm.cached_buffer);
    fm.valid = false;
  }
}

void Flow::FlowMap::Init(Model m, HoldInputMode hold_in) {
  assert(!valid);
  valid = true;
  // Synchronous codecs can also emit multiple frames for a single input.
  if (m == Model::ASYNCCOMMON || m == Model::SYNC)
    set_output_behavior = &FlowMap::SetOutputToQueueBehavior;
  else
    set_output_behavior = &FlowMap::SetOutputBehavior;
  hold_input = hold_in;
}

void Flow::FlowMap::SetOutputBehavior(
    const std::shared_ptr<MediaBuffer> &output) {
  cached_buffer = output;
}
void Flow::FlowMap::SetOutputToQueueBehavior(
    const std::shared_ptr<MediaBuffer> &output) {
  cached_buffers.push_back(output);
}

Flow::Input::Input(Input &&in) : Input() {
  if (in.valid) {
    Init(in.flow, in.thread_model, in.max_cache_num, in.mode_when_full,
         in.fetch_block, std::move(in.coroutine));
    cached_buffers.swap(in.cached_buffers);
    cached_buffer.swap(in.cached_buffer);
    in.valid = false;
  }
}

void Flow::Input::Init(Flow *f, Model m, int mcn, InputMode im, bool f_block,
                       std::shared_ptr<FlowCoroutine> fc) {
  assert(!valid);
  valid = true;
  flow = f;
  thread_model = m;
  fetch_block = f_block;
  max_cache_num = mcn;
  mode_when_full = im;
  switch (m) {
  case Model::ASYNCCOMMON:
    send_input_behavior = &Input::ASyncSendInputCommonBehavior;
    break;
  case Model::ASYNCATOMIC:
    send_input_behavior = &Input::ASyncSendInputAtomicBehavior;
    break;
  case Model::SYNC:
    send_input_behavior = &Input::SyncSendInputBehavior;
    coroutine = fc;
    break;
  default:
    break;
  }
  switch (im) {
  case InputMode::BLOCKING:
    async_full_behavior = &Input::ASyncFullBlockingBehavior;
    break;
  case InputMode::DROPFRONT:
    async_full_behavior = &Input::ASyncFullDropFrontBehavior;
    break;
  case InputMode::DROPCURRENT:
    async_full_behavior = &Input::ASyncFullDropCurrentBehavior;
    break;
  default:
    break;
  }
}

bool Flow::SetAsSource(const std::vector<int> &output_slots, FunctionProcess f,
                       const std::string &mark) {
  source_start_cond_mtx = std::make_shared<ConditionLockMutex>();
  if (!source_start_cond_mtx)
    return false;
  SlotMap sm;
  sm.input_slots = std::vector<int>{0};
  sm.output_slots = output_slots;
  sm.process = f;
  sm.thread_model = Model::SYNC;
  sm.mode_when_full = InputMode::DROPFRONT;
  if (!InstallSlotMap(sm, mark, 0)) {
    RKMEDIA_LOGI("Fail to InstallSlotMap, read %s\n", mark.c_str());
    return false;
  }
  return true;
}

bool Flow::InstallSlotMap(SlotMap &map, const std::string &mark,
                          int exp_process_time) {
  RKMEDIA_LOGD("%s, thread_model=%d, mode_when_full=%d\n", mark.c_str(),
               (int)map.thread_model, (int)map.mode_when_full);
  // parameters validity check
  auto &in_slots = map.input_slots;
  if (!map.process || map.thread_model <= Model::NONE ||
      (in_slots.empty() && map.thread_model != Model::ASYNCATOMIC) ||
      map.thread_model > Model::SYNC || map.mode_when_full < InputMode::NONE ||
      map.mode_when_full > InputMode::DROPCURRENT ||
      (map.thread_model == Model::ASYNCATOMIC &&
       (!std::isfinite(map.interval) || map.interval < 0.000001f ||
        static_cast<double>(map.interval) > INT_MAX)) ||
      (map.thread_model == Model::ASYNCCOMMON &&
       (map.input_maxcachenum.size() < in_slots.size() ||
        map.mode_when_full == InputMode::NONE)))
    return false;
  if (in_slots.size() > 1 && map.thread_model == Model::SYNC) {
    RKMEDIA_LOGI("More than 1 input to flow, can not set sync input\n");
    return false;
  }
  if (!check_slots(in_slots, "input"))
    return false;
  bool ret = true;
  for (int i : in_slots) {
    if (i >= (int)v_input.size())
      continue;
    if (v_input[i].valid) {
      RKMEDIA_LOGI("input slot %d has been set\n", i);
      ret = false;
    }
  }
  if (!ret)
    return false;

  auto &out_slots = map.output_slots;
  if (!check_slots(out_slots, "output"))
    return false;
  for (int i : out_slots) {
    if (i >= (int)downflowmap.size())
      continue;
    if (downflowmap[i].valid) {
      RKMEDIA_LOGI("output slot %d has been set\n", i);
      ret = false;
    }
  }
  if (!ret)
    return false;

  auto c = std::make_shared<FlowCoroutine>(this, map.thread_model, map.process,
                                           map.interval);
  if (!c) {
    errno = ENOMEM;
    return false;
  }
  c->Bind(in_slots, out_slots);
  c->SetMarkName(mark);
  c->SetExpectProcessTime(exp_process_time);
  // Installations are serialized during construction. A timer may already
  // be using the slot arrays. Pause it before acquiring the queue lock
  // needed by its callback and by workers waiting for their first input.
  std::vector<std::unique_lock<std::mutex>> timers;
  for (auto &worker : coroutines)
    worker->PauseTimer(timers);
  AutoLockMutex guard(cond_mtx);
  if (!enable || quit)
    return false;
  if (!in_slots.empty()) {
    int max_idx = *std::max_element(in_slots.begin(), in_slots.end());
    if ((int)v_input.size() <= max_idx)
      v_input.resize(max_idx + 1);
    for (size_t i = 0; i < in_slots.size(); i++) {
      v_input[in_slots[i]].Init(
          this, map.thread_model,
          (map.thread_model == Model::ASYNCCOMMON) ? map.input_maxcachenum[i]
                                                   : 0,
          map.mode_when_full,
          (map.thread_model == Model::ASYNCCOMMON && map.fetch_block.size() > i)
              ? map.fetch_block[i]
              : true,
          c);
      input_slot_num++;
    }
  }
  if (!out_slots.empty()) {
    int max_idx = *std::max_element(out_slots.begin(), out_slots.end());
    if ((int)downflowmap.size() <= max_idx)
      downflowmap.resize(max_idx + 1);
    for (size_t i = 0; i < out_slots.size(); i++) {
      downflowmap[out_slots[i]].Init(
          map.thread_model,
          map.hold_input.size() > i ? map.hold_input[i] : HoldInputMode::NONE);
      out_slot_num++;
    }
  }

  coroutines.push_back(c);
  if (c->Start())
    return true;
  coroutines.pop_back();
  for (int i : in_slots) {
    v_input[i].valid = false;
    v_input[i].coroutine.reset();
    --input_slot_num;
  }
  for (int i : out_slots) {
    downflowmap[i].valid = false;
    --out_slot_num;
  }
  return false;
}

void Flow::FlowMap::AddFlow(std::shared_ptr<Flow> flow, int index) {
  AutoLockMutex _lg(list_mtx);

  // A downstream flow may have several distinct input slots.
  for (const auto &connection : flows)
    if (connection.flow == flow && connection.index_of_in == index)
      return;
  flows.emplace_back(flow, index);
}

void Flow::FlowMap::RemoveFlow(std::shared_ptr<Flow> flow) {
  AutoLockMutex _lg(list_mtx);
  flows.remove_if([&flow](FlowInputMap &fm) { return fm == flow; });
}

FlowConnection::Result FlowConnection::Update(
    Flow &source, std::shared_ptr<Flow> sink, int output, int input,
    bool add) {
  if (!sink || &source == sink.get() || source.out_slot_num <= 0 ||
      input < 0 || static_cast<size_t>(input) >= sink->v_input.size() ||
      !sink->v_input[input].valid || output < 0 ||
      static_cast<size_t>(output) >= source.downflowmap.size() ||
      !source.downflowmap[output].valid)
    return Invalid;

  // Edges own their sinks. Serialize additions so simultaneous opposite
  // requests cannot both pass the cycle check. Walk one list at a time,
  // keeping references until after all locks have been released.
  static std::mutex additions;
  std::vector<std::shared_ptr<Flow>> nodes;
  {
    std::unique_lock<std::mutex> graph(additions, std::defer_lock);
    if (add) {
      graph.lock();
      std::unordered_set<Flow *> seen;
      nodes.push_back(sink);
      seen.insert(sink.get());
      for (size_t i = 0; i < nodes.size(); ++i) {
        for (auto &map : nodes[i]->downflowmap) {
          if (!map.valid)
            continue;
          AutoLockMutex guard(map.list_mtx);
          for (auto &edge : map.flows) {
            if (edge.flow.get() == &source)
              return Invalid;
            if (seen.insert(edge.flow.get()).second)
              nodes.push_back(edge.flow);
          }
        }
      }
    }

    auto &map = source.downflowmap[output];
    AutoLockMutex guard(map.list_mtx);
    auto it = std::find_if(map.flows.begin(), map.flows.end(),
                           [&](const Flow::FlowInputMap &edge) {
                             return edge.flow == sink && edge.index_of_in == input;
                           });
    if ((it != map.flows.end()) == add)
      return Unchanged;
    if (add)
      map.flows.emplace_back(sink, input);
    else
      map.flows.erase(it);
  }
  source.UpdateDownFlowCount();
  return Changed;
}

bool Flow::AddDownFlow(std::shared_ptr<Flow> down, int out_slot_index,
                       int in_slot_index_of_down) {
  return FlowConnection::Update(*this, down, out_slot_index,
                                in_slot_index_of_down, true) !=
         FlowConnection::Invalid;
}

void Flow::RemoveDownFlow(std::shared_ptr<Flow> down) {
  if (!down || out_slot_num <= 0)
    return;
  for (auto &dm : downflowmap)
    if (dm.valid)
      dm.RemoveFlow(down);
  UpdateDownFlowCount();
}

void Flow::UpdateDownFlowCount() {
  if (!source_start_cond_mtx)
    return;
  // A removal can drop several edges or none. Count actual connections
  // under the same lock used by a source waiting for its first consumer.
  AutoLockMutex guard(*source_start_cond_mtx);
  down_flow_num = 0;
  for (auto &dm : downflowmap) {
    if (!dm.valid)
      continue;
    AutoLockMutex lock(dm.list_mtx);
    if (dm.flows.size() >= static_cast<size_t>(INT_MAX - down_flow_num)) {
      down_flow_num = INT_MAX;
      break;
    }
    down_flow_num += static_cast<int>(dm.flows.size());
  }
  if (down_flow_num)
    source_start_cond_mtx->notify();
}

void Flow::SendInput(std::shared_ptr<MediaBuffer> &input, int in_slot_index) {
  if (in_slot_index < 0 || in_slot_index >= static_cast<int>(v_input.size()) ||
      !v_input[in_slot_index].valid) {
    errno = EINVAL;
    RKMEDIA_LOGE("Input slot[%d] is invalid!\n", in_slot_index);
    return;
  }
  if (enable) {
    {
      AutoLockMutex guard(cond_mtx);
      if (fps_out == 0)
        return;
      if (fps_in > 0 && fps_out > 0) {
        if (fps_cnt < 0)
          fps_cnt = fps_in - fps_out;
        int64_t next = static_cast<int64_t>(fps_cnt) + fps_out;
        if (next < fps_in) {
          fps_cnt = static_cast<int>(next);
          return;
        }
        fps_cnt = static_cast<int>(next - fps_in);
      }
    }

    auto &in = v_input[in_slot_index];
#ifdef RKMEDIA_TIMESTAMP_DEBUG
    if (input) {
      std::string node_name = std::string(GetFlowTag()) + ":SendInput";
      input->TimeStampRecord(node_name, gettimeofday());
    }
#endif // RKMEDIA_TIMESTAMP_DEBUG
    CALL_MEMBER_FN(in, in.send_input_behavior)(input);
  }
}

bool Flow::SetOutput(const std::shared_ptr<MediaBuffer> &output,
                     int out_slot_index) {
  if (out_slot_index < 0 ||
      out_slot_index >= static_cast<int>(downflowmap.size()) ||
      !downflowmap[out_slot_index].valid) {
    errno = EINVAL;
    RKMEDIA_LOGE("Output slot[%d] is invalid!\n", out_slot_index);
    return false;
  }

#ifdef RKMEDIA_TIMESTAMP_DEBUG
  std::string node_name = std::string(GetFlowTag()) + ":SetOutput";
  if (output)
    output->TimeStampRecord(node_name, gettimeofday());
#endif // RKMEDIA_TIMESTAMP_DEBUG

  if (output) {
    OutputCallBack callback;
    CallBackHandler handler;
    {
      AutoLockMutex guard(cond_mtx);
      callback = out_callback_;
      handler = out_handler_;
      if (callback)
        ++event_handler_->active_outputs;
    }
    if (callback) {
      struct Delivery {
        Flow &flow;
        ~Delivery() {
          AutoLockMutex guard(flow.cond_mtx);
          if (!--flow.event_handler_->active_outputs && !flow.out_callback_)
            flow.cond_mtx.notify();
        }
      } delivery{*this};
      callback(handler, output);
    }
  }

  if (enable) {
    auto &out = downflowmap[out_slot_index];
    CALL_MEMBER_FN(out, out.set_output_behavior)(output);
    return true;
  }
  return false;
}

bool Flow::ParseWrapFlowParams(const char *param,
                               std::map<std::string, std::string> &flow_params,
                               std::list<std::string> &sub_param_list) {
  sub_param_list = ParseFlowParamToList(param);
  if (sub_param_list.empty())
    return false;
  if (!parse_media_param_map(sub_param_list.front().c_str(), flow_params))
    return false;
  sub_param_list.pop_front();
  if (flow_params[KEY_NAME].empty()) {
    RKMEDIA_LOGI("missing key name\n");
    return false;
  }
  return true;
}

std::shared_ptr<EventHandler> Flow::CurrentEventHandler() {
  if (auto local = EventHandler::CurrentFor(this))
    return local;
  AutoLockMutex guard(cond_mtx);
  return event_handler_ ? event_handler_->handler : nullptr;
}

void Flow::RegisterEventHandler(std::shared_ptr<Flow> flow, EventHook proc) {
  if (!flow || !proc)
    return;
  auto next = std::make_shared<EventHandler>();
  {
    AutoLockMutex guard(cond_mtx);
    if (!event_handler_)
      event_handler_.reset(new EventSlot);
    next->Start(this, flow, proc, next);
    next.swap(event_handler_->handler);
  }
  if (next)
    next->UnRegisterEventHook();
}

void Flow::UnRegisterEventHandler() {
  std::shared_ptr<EventHandler> previous;
  {
    AutoLockMutex guard(cond_mtx);
    if (!event_handler_ || !event_handler_->handler)
      return;
    auto local = EventHandler::CurrentFor(this);
    if (local && local != event_handler_->handler)
      return;
    previous.swap(event_handler_->handler);
  }
  previous->UnRegisterEventHook();
}

void Flow::NotifyToEventHandler(EventParamPtr param, int type) {
  if (!param)
    return;
  if (auto handler = CurrentEventHandler())
    handler->NotifyToEventHandler(std::make_shared<EventMessage>(this, param, type));
}

void Flow::NotifyToEventHandler(int id, int type) {
  if (auto handler = CurrentEventHandler())
    handler->NotifyToEventHandler(std::make_shared<EventMessage>(
        this, std::make_shared<EventParam>(id), type));
}

void Flow::EventHookWait() {
  if (auto handler = CurrentEventHandler())
    handler->EventHookWait();
}

MessagePtr Flow::GetEventMessage() {
  auto handler = CurrentEventHandler();
  return handler ? handler->GetEventMessage() : nullptr;
}

EventParamPtr Flow::GetEventParam(MessagePtr msg) {
  if (msg)
    return msg->GetEventParam();
  return nullptr;
}

void Flow::Input::SyncSendInputBehavior(std::shared_ptr<MediaBuffer> &input) {
  AutoLockMutex lock(mtx);
  cached_buffer = input;
  coroutine->RunOnce();
  cached_buffer.reset();
}

void Flow::Input::ASyncSendInputCommonBehavior(
    std::shared_ptr<MediaBuffer> &input) {
  std::shared_ptr<MediaBuffer> retired;
  AutoLockMutex guard(flow->cond_mtx);
  if (!flow->enable)
    return;
  if (max_cache_num > 0 &&
      cached_buffers.size() >= static_cast<size_t>(max_cache_num)) {
    // Preserve the original callback type. The flag is local, never shared
    // between threads. Release any discarded buffer outside the queue lock.
    bool drop_front = false;
    if (!(this->*async_full_behavior)(drop_front))
      return;
    if (drop_front) {
      retired = std::move(cached_buffers.front());
      cached_buffers.pop_front();
    }
  }
  cached_buffers.push_back(input);
  if (cached_buffers.size() == 1)
    flow->cond_mtx.notify();
}

void Flow::Input::ASyncSendInputAtomicBehavior(
    std::shared_ptr<MediaBuffer> &input) {
  std::shared_ptr<MediaBuffer> next(input);
  AutoLockMutex guard(spin_mtx);
  if (flow->enable)
    cached_buffer.swap(next);
}

bool Flow::Input::ASyncFullBlockingBehavior(volatile bool &) {
  while (flow->enable &&
         cached_buffers.size() >= static_cast<size_t>(max_cache_num))
    flow->cond_mtx.wait();
  return flow->enable;
}

bool Flow::Input::ASyncFullDropFrontBehavior(volatile bool &drop_front) {
  drop_front = true;
  return true;
}

bool Flow::Input::ASyncFullDropCurrentBehavior(volatile bool &) {
  return false;
}

std::string gen_datatype_rule(std::map<std::string, std::string> &values) {
  const ParameterView params(values);
  const auto &input = params[KEY_INPUTDATATYPE];
  const auto &output = params[KEY_OUTPUTDATATYPE];
  // Generic filters need no rule. Each factory decides whether it needs one.
  if (input.empty() || output.empty())
    return {};
  std::string rule;
  PARAM_STRING_APPEND(rule, KEY_INPUTDATATYPE, input);
  PARAM_STRING_APPEND(rule, KEY_OUTPUTDATATYPE, output);
  return rule;
}

Model GetModelByString(const std::string &model) {
  static const std::map<std::string, Model> model_map = {
      {KEY_ASYNCCOMMON, Model::ASYNCCOMMON},
      {KEY_ASYNCATOMIC, Model::ASYNCATOMIC},
      {KEY_SYNC, Model::SYNC}};
  auto it = model_map.find(model);
  if (it != model_map.end())
    return it->second;
  return Model::NONE;
}

InputMode GetInputModelByString(const std::string &in_model) {
  static const std::map<std::string, InputMode> in_model_map = {
      {KEY_BLOCKING, InputMode::BLOCKING},
      {KEY_DROPFRONT, InputMode::DROPFRONT},
      {KEY_DROPCURRENT, InputMode::DROPCURRENT}};
  auto it = in_model_map.find(in_model);
  if (it != in_model_map.end())
    return it->second;
  return InputMode::NONE;
}

static bool ParseInterval(const std::string &rate, float &interval) {
  const auto slash = rate.find('/');
  double fps;
  if (slash == std::string::npos) {
    char *end;
    errno = 0;
    fps = std::strtod(rate.c_str(), &end);
    if (errno || !ParsedEntireValue(rate, end) || !std::isfinite(fps) || fps <= 0)
      return false;
  } else {
    int num, den;
    if (!ParseInt(rate.substr(0, slash), num) || num <= 0 ||
        !ParseInt(rate.substr(slash + 1), den) || den <= 0)
      return false;
    fps = static_cast<double>(num) / den;
  }
  if (fps < 1000.0 / INT_MAX || fps > 1e9)
    return false;
  const auto ms = static_cast<float>(1000.0 / fps);
  if (static_cast<double>(ms) > INT_MAX)
    return false;
  interval = ms;
  return true;
}

void ParseParamToSlotMap(std::map<std::string, std::string> &values,
                         SlotMap &sm, int &input_maxcachenum) {
  const ParameterView params(values);
  const auto &rate = params[KEY_FPS];
  if (!rate.empty() && !ParseInterval(rate, sm.interval))
    RKMEDIA_LOGW("Ignoring invalid flow frame rate\n");
  sm.thread_model = GetModelByString(params[KEK_THREAD_SYNC_MODEL]);
  sm.mode_when_full = GetInputModelByString(params[KEK_INPUT_MODEL]);
  const auto &cache_num_str = params[KEY_INPUT_CACHE_NUM];
  int cache_num = -1;
  if (!cache_num_str.empty()) {
    if (ParseInt(cache_num_str, cache_num) && cache_num >= 0)
      input_maxcachenum = cache_num;
    else
      RKMEDIA_LOGW("Ignoring invalid input cache size\n");
  }
}

// An aliasing shared_ptr can point at a different address while owning
// the same object. Neither form should keep a buffer alive through itself.
template <typename T>
static bool OwnsOutput(const std::shared_ptr<T> &ptr,
                       const std::shared_ptr<MediaBuffer> &output) {
  return ptr.get() == output.get() ||
         (!ptr.owner_before(output) && !output.owner_before(ptr));
}

size_t FlowOutputHoldInput(std::shared_ptr<MediaBuffer> &out_buffer,
                           const MediaBufferVector &input_vector) {
  if (!out_buffer)
    return 0;
  size_t i = 0;
  for (; i < input_vector.size(); i++)
    if (!OwnsOutput(input_vector[i], out_buffer))
      out_buffer->SetRelatedSPtr(input_vector[i],
                                  i <= INT_MAX ? static_cast<int>(i) : -1);
  return i;
}

size_t FlowOutputInheritFromInput(std::shared_ptr<MediaBuffer> &out_buffer,
                                  const MediaBufferVector &input_vector) {
  if (!out_buffer)
    return 0;
  auto &vec = out_buffer->GetRelatedSPtrs();
  const auto initial = vec.size();
  for (const auto &input : input_vector) {
    if (!input || OwnsOutput(input, out_buffer))
      continue;
    for (const auto &item : input->GetRelatedSPtrs())
      if (!OwnsOutput(item, out_buffer))
        vec.push_back(item);
  }
  return vec.size() - initial;
}

std::string JoinFlowParam(
    const std::string &flow_param,
    const std::vector<std::string> &element_params) {
  std::string ret(flow_param);
  for (const auto &elem_param : element_params)
    ret.append(1, FLOW_PARAM_SEPARATE_CHAR).append(elem_param);
  return ret;
}

std::list<std::string> ParseFlowParamToList(const char *param) {
  std::list<std::string> separate_list;
  if (!parse_media_param_list(param, separate_list, FLOW_PARAM_SEPARATE_CHAR) ||
      separate_list.size() < 2)
    separate_list.clear();
  return separate_list;
}

} // namespace easymedia
