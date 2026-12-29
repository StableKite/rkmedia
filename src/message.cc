// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "message.h"

#include <algorithm>

namespace easymedia {
namespace {

// The legacy callback receives a bool reference. Only its own thread can
// change that bool safely. Publish cancellation at the next wait or dequeue.
struct HookContext {
  Flow *owner;
  EventHandler *handler;
  std::shared_ptr<EventHandler> lifetime;
  bool running;
};

thread_local HookContext *worker = nullptr;

void StopCurrent(EventHandler *handler) {
  if (worker && worker->handler == handler)
    worker->running = false;
}

void RemoveMatching(MessagePtrQueue &messages, const MessagePtr &msg,
                    MessagePtrQueue &retired) {
  const int id = msg->GetEventParam()->GetId();
  for (auto &entry : messages) {
    if (entry->GetEventParam()->GetId() == id)
      retired.push_back(std::move(entry));
  }
  messages.erase(std::remove(messages.begin(), messages.end(), nullptr),
                 messages.end());
}

} // namespace

std::shared_ptr<EventHandler> EventHandler::CurrentFor(Flow *owner) {
  return worker && worker->owner == owner ? worker->lifetime : nullptr;
}

void EventHandler::RegisterEventHook(std::shared_ptr<Flow> flow, EventHook proc) {
  UnRegisterEventHook();
  Start(flow.get(), flow, proc, nullptr);
}

// A direct user of EventHandler may replace its worker before an earlier
// callback returns. Never let the retiring callback consume its successor's
// messages or wait on its condition. Caller holds event_cond_mtx_.
bool EventHandler::IsRetiredHook() const {
  return worker && worker->handler == this &&
         (!event_thread_ || event_thread_->get_id() != std::this_thread::get_id());
}

void EventHandler::Start(Flow *owner, std::shared_ptr<Flow> flow, EventHook proc,
                         std::shared_ptr<EventHandler> lifetime) {
  if (!flow || !proc)
    return;
  AutoLockMutex guard(event_cond_mtx_);
  if (event_thread_)
    return;
  process_ = proc;
  event_thread_loop_ = true;
  event_thread_.reset(new std::thread([this, owner, flow, proc, lifetime] {
    HookContext context{owner, this, lifetime, true};
    worker = &context;
    proc(flow, context.running);
    worker = nullptr;
  }));
}

void EventHandler::UnRegisterEventHook() {
  std::unique_ptr<std::thread> thread;
  MessagePtrQueue retired;
  {
    AutoLockMutex guard(event_cond_mtx_);
    if (IsRetiredHook()) {
      StopCurrent(this);
      return;
    }
    StopCurrent(this);
    event_thread_loop_ = false;
    process_ = nullptr;
    thread = std::move(event_thread_);
    retired.swap(event_msgs_);
    event_cond_mtx_.notify();
  }
  // The callback can call back into Flow during shutdown.
  if (thread && thread->joinable()) {
    if (thread->get_id() == std::this_thread::get_id())
      thread->detach();
    else
      thread->join();
  }
}

void EventHandler::EventHookWait() {
  AutoLockMutex guard(event_cond_mtx_);
  if (event_thread_ && !IsRetiredHook() && event_msgs_.empty())
    event_cond_mtx_.wait();
  if (IsRetiredHook())
    StopCurrent(this);
}

void EventHandler::SignalEventHook() {
  AutoLockMutex guard(event_cond_mtx_);
  event_cond_mtx_.notify();
}

MessagePtr EventHandler::GetEventMessage() {
  AutoLockMutex guard(event_cond_mtx_);
  if (IsRetiredHook()) {
    StopCurrent(this);
    return nullptr;
  }
  if (event_msgs_.empty())
    return nullptr;
  auto msg = std::move(event_msgs_.front());
  event_msgs_.erase(event_msgs_.begin());
  return msg;
}

void EventHandler::CleanRepeatMessage(MessagePtr msg) {
  if (!msg || !msg->GetEventParam())
    return;
  MessagePtrQueue retired;
  AutoLockMutex guard(event_cond_mtx_);
  RemoveMatching(event_msgs_, msg, retired);
}

void EventHandler::InsertMessage(MessagePtr msg, bool front) {
  if (!msg || !msg->GetEventParam())
    return;
  AutoLockMutex guard(event_cond_mtx_);
  event_msgs_.insert(front ? event_msgs_.begin() : event_msgs_.end(),
                     std::move(msg));
  event_cond_mtx_.notify();
}

void EventHandler::NotifyToEventHandler(MessagePtr msg) {
  if (!msg || !msg->GetEventParam())
    return;
  MessagePtrQueue retired;
  AutoLockMutex guard(event_cond_mtx_);
  if (!event_thread_ || !process_ || !event_thread_loop_)
    return;
  if (msg->GetType() == MESSAGE_TYPE_UNIQUE)
    RemoveMatching(event_msgs_, msg, retired);
  const bool front = msg->GetType() == MESSAGE_TYPE_LIFO;
  event_msgs_.insert(front ? event_msgs_.begin() : event_msgs_.end(),
                     std::move(msg));
  event_cond_mtx_.notify();
}

} // namespace easymedia
