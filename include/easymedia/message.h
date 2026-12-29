// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_MESSAGE_H_
#define EASYMEDIA_MESSAGE_H_

#include <stdint.h>
#include <cstdlib>
#include <exception>
#include <memory>
#include <new>
#include <string.h>
#include <sys/time.h>
#include <thread>
#include <vector>

#include "lock.h"
#include "message_type.h"

namespace easymedia {

class EventMessage;
class Flow;

class EventParam {
public:
  EventParam() = delete;
  EventParam(int id, int param = 0)
      : id_(id), param_(param), params_(nullptr), params_size_(0) {}
  EventParam(const EventParam &other)
      : EventParam(other.id_, other.param_) {
    if (other.params_size_ > 0) {
      params_ = malloc(other.params_size_);
      if (!params_) {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
        throw std::bad_alloc();
#else
        std::terminate();
#endif
      }
      params_size_ = other.params_size_;
      memcpy(params_, other.params_, params_size_);
    }
  }
  EventParam &operator=(EventParam other) {
    std::swap(id_, other.id_);
    std::swap(param_, other.param_);
    std::swap(params_, other.params_);
    std::swap(params_size_, other.params_size_);
    return *this;
  }
  ~EventParam() { free(params_); }
  // On success ownership transfers to the event. Use malloc-compatible data.
  int SetParams(void *params, int size) {
    if (size < 0 || (!params && size))
      return -1;
    if (params_ != params)
      free(params_);
    params_ = params;
    params_size_ = size;
    return 0;
  }
  int GetId() { return id_; }
  int GetParam() { return param_; }
  void *GetParams() { return params_; }
  int GetParamsSize() { return params_size_; }

private:
  int id_;
  int param_;
  void *params_;
  int params_size_;
};

typedef std::shared_ptr<EventParam> EventParamPtr;

class EventMessage {
public:
  EventMessage() : sender_(nullptr), type_(MESSAGE_TYPE_FIFO) {}
  EventMessage(void *sender, EventParamPtr param, int type = 0)
      : sender_(sender), param_(param), type_(type) {}
  ~EventMessage() {}
  void *GetSender() { return sender_; }
  EventParamPtr GetEventParam() { return param_; }
  int GetType() { return type_; }

private:
  void *sender_;
  EventParamPtr param_;
  int type_;
};

// A long-running hook must call EventHookWait or GetEventMessage on its
// source each iteration. Cancellation updates loop in the hook thread.
typedef int (*EventHook)(std::shared_ptr<Flow> flow, bool &loop);
typedef std::shared_ptr<EventMessage> MessagePtr;
typedef std::vector<MessagePtr> MessagePtrQueue;

class EventHandler {
public:
  EventHandler() : process_(nullptr), event_thread_loop_(false) {}
  virtual ~EventHandler() { UnRegisterEventHook(); }

  void RegisterEventHook(std::shared_ptr<Flow> flow, EventHook proc);
  void UnRegisterEventHook();
  void EventHookWait();
  void SignalEventHook();

  void CleanRepeatMessage(MessagePtr msg);
  void InsertMessage(MessagePtr msg, bool front = false);
  MessagePtr GetEventMessage();
  void NotifyToEventHandler(MessagePtr msg);

private:
  friend class Flow;
  void Start(Flow *owner, std::shared_ptr<Flow> flow, EventHook proc,
             std::shared_ptr<EventHandler> lifetime);
  static std::shared_ptr<EventHandler> CurrentFor(Flow *owner);
  bool IsRetiredHook() const;
  EventHook process_;
  bool event_thread_loop_;
  std::unique_ptr<std::thread> event_thread_;
  MessagePtrQueue event_msgs_;
  ConditionLockMutex event_cond_mtx_;
  // Retain the original layout for existing C++ clients. The queue and wait
  // predicate now use the same lock to prevent lost notifications.
  ReadWriteLockMutex event_queue_mtx_;
};

} // namespace easymedia

#endif // EASYMEDIA_MESSAGE_H_
