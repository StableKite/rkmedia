// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "../parse_number.h"
#include "buffer.h"
#include "filter.h"

#include <atomic>
#include <utility>

namespace easymedia {

class ThroughGuard : public Filter {
public:
  ThroughGuard(const char *param);
  virtual ~ThroughGuard() = default;
  static const char *GetFilterName() { return "through_guard"; }
  virtual int Process(std::shared_ptr<MediaBuffer> input,
                      std::shared_ptr<MediaBuffer> &output) override;
  virtual int IoCtrl(unsigned long int request, ...) override;

private:
  std::atomic<int> allow_through_count;
};

ThroughGuard::ThroughGuard(const char *param) : allow_through_count(0) {
  std::map<std::string, std::string> params;
  if (!parse_media_param_map(param, params)) {
    SetError(-EINVAL);
    return;
  }

  const auto &value = ParameterView(params)[KEY_ALLOW_THROUGH_COUNT];
  if (!value.empty()) {
    int count;
    if (!ParseInt(value, count)) {
      SetError(-EINVAL);
      return;
    }
    allow_through_count.store(count, std::memory_order_relaxed);
  }
}

int ThroughGuard::Process(std::shared_ptr<MediaBuffer> input,
                          std::shared_ptr<MediaBuffer> &output) {
  if (!input)
    return -EINVAL;
  // Only the quota is shared. Reserve one frame without underflow or
  // losing a concurrent replacement of the remaining count.
  int count = allow_through_count.load(std::memory_order_relaxed);
  while (count > 0) {
    if (allow_through_count.compare_exchange_weak(count, count - 1,
                                                  std::memory_order_relaxed)) {
      output = std::move(input);
      return 0;
    }
  }

  return 1;
}

int ThroughGuard::IoCtrl(unsigned long int request, ...) {
  if (request != S_ALLOW_THROUGH_COUNT)
    return -1;
  va_list vl;
  va_start(vl, request);
  int *arg = va_arg(vl, int *);
  va_end(vl);

  if (!arg)
    return -1;
  allow_through_count.store(*arg, std::memory_order_relaxed);
  return 0;
}

DEFINE_COMMON_FILTER_FACTORY(ThroughGuard)
const char *FACTORY(ThroughGuard)::ExpectedInputDataType() {
  return TYPE_ANYTHING;
}
const char *FACTORY(ThroughGuard)::OutPutDataType() { return TYPE_ANYTHING; }
} // namespace easymedia
