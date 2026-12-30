// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef __MOVE_DETECTION_FLOW__
#define __MOVE_DETECTION_FLOW__

#include <condition_variable>

#include "flow.h"
#include "media_reflector.h"

#include <move_detect/move_detection.h>

#include "buffer.h"
#include "media_type.h"

namespace easymedia {

bool md_process(Flow *f, MediaBufferVector &input_vector);

class MoveDetectionFlow : public Flow {
public:
  MoveDetectionFlow(const char *param);
  ~MoveDetectionFlow() override;
  static const char *GetFlowName() { return "move_detec"; }
  // Private capability query for builds without RTTI. A display tag can be
  // changed by the caller and does not identify a concrete flow type.
  static constexpr unsigned long GetMotionFlow = 10799;
  int Control(unsigned long int request, ...) override;
  std::shared_ptr<MediaBuffer> LookForMdResult(int64_t ustimestamp,
                                               int timeout_us);

protected:
  std::unique_ptr<ROI_INFO[]> roi_in, pending;
  int roi_cnt = 0;
  struct md_ctx *md_ctx = nullptr;
  bool roi_enable = true;
  int sensitivity = 0;
  int pending_count = 0;
  std::mutex md_roi_mtx;
  void InsertMdResult(std::shared_ptr<MediaBuffer> &buffer);

private:
  static constexpr size_t MaxResults = 4096;
  INFO_LIST info_list[MaxResults + 1];
  std::vector<uint8_t> scratch;
  int ori_width, ori_height;
  int ds_width, ds_height;
  std::mutex md_results_mtx;
  std::condition_variable con_var;
  std::list<std::shared_ptr<MediaBuffer>> md_results;
  friend bool md_process(Flow *f, MediaBufferVector &input_vector);
};

} // namespace easymedia

#endif // __MOVE_DETECTION_FLOW__
