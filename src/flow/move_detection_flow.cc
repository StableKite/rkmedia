// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "move_detection_flow.h"

#include "detection.h"
#include "message.h"

#include <chrono>
#include <limits>

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_ALGO_MD

namespace easymedia {

static constexpr int MaxRegions =
    sizeof(MoveDetectEvent::data) / sizeof(MoveDetecInfo);

bool md_process(Flow *f, MediaBufferVector &input) {
  auto &md = *static_cast<MoveDetectionFlow *>(f);
  if (input.empty() || !input.front())
    return false;
  auto &src = *input.front();
  {
    detection::Luma y(&src, md.ds_width, md.ds_height, md.scratch);
    if (!y.Get())
      return false;
    bool enabled;
    {
      std::lock_guard<std::mutex> guard(md.md_roi_mtx);
      if (md.pending) {
        md.roi_in.swap(md.pending);
        md.pending.reset();
        md.roi_cnt = md.pending_count;
      }
      enabled = md.roi_enable;
      if (md.sensitivity) {
        if (move_detection_set_sensitivity(md.md_ctx, md.sensitivity))
          return false;
        md.sensitivity = 0;
      }
    }
    for (int i = 0; i < md.roi_cnt; ++i) {
      md.roi_in[i].flag = enabled;
      md.roi_in[i].is_move = 0;
    }
    memset(md.info_list, 0, sizeof(md.info_list));
    move_detection(md.md_ctx, y.Get(), md.roi_in.get(), md.info_list);
  }

  int first = 0;
  while (first < md.roi_cnt &&
         !(md.roi_in[first].flag && md.roi_in[first].is_move))
    ++first;
  if (first < md.roi_cnt) {
    MoveDetectEvent event{};
    event.ori_width = md.ori_width;
    event.ori_height = md.ori_height;
    event.ds_width = md.ds_width;
    event.ds_height = md.ds_height;
    for (int i = first; i < md.roi_cnt; ++i) {
      auto &roi = md.roi_in[i];
      if (roi.flag && roi.is_move)
        detection::CopyRect(event.data[event.info_cnt++], roi);
    }
    md.DispatchEvent(&event, MSG_FLOW_EVENT_INFO_MOVEDETECTION, sizeof(event));
  }

  size_t count = 0;
  while (count < MoveDetectionFlow::MaxResults && md.info_list[count].flag)
    ++count;
  std::shared_ptr<MediaBuffer> result;
  if (count) {
    // MPP expects a terminating zero flag even for a full list.
    const size_t size = (count + 1) * sizeof(INFO_LIST);
    // The encoder takes a pointer to metadata. Keep the hardware allocation
    // on legacy MPP builds and allow CPU-only detection without a DRM device.
#if defined(RKMEDIA_MPP_HAS_KEY_MV_LIST) && (defined(LIBION) || defined(LIBDRM))
    result = MediaBuffer::Alloc(size, MediaBuffer::MemType::MEM_HARD_WARE);
#endif
    if (!result)
      result = MediaBuffer::Alloc(size, MediaBuffer::MemType::MEM_COMMON);
    if (!result || !result->GetPtr())
      return false;
    result->BeginCPUAccess(false);
    memcpy(result->GetPtr(), md.info_list, size);
    result->EndCPUAccess(false);
    result->SetValidSize(size);
  } else {
    result = std::make_shared<MediaBuffer>();
    result->SetValidSize(0);
  }
  result->SetAtomicClock(src.GetAtomicClock());
  md.InsertMdResult(result);
  return true;
}

std::shared_ptr<MediaBuffer>
MoveDetectionFlow::LookForMdResult(int64_t atomic_clock, int timeout_us) {
  using namespace std::chrono;
  const auto deadline = steady_clock::now() + microseconds(timeout_us);
  std::unique_lock<std::mutex> lock(md_results_mtx);
  std::shared_ptr<MediaBuffer> nearest;
  auto best = std::numeric_limits<uint64_t>::max();
  for (;;) {
    for (auto &item : md_results) {
      const auto ts = item->GetAtomicClock();
      const uint64_t delta = ts < atomic_clock ? uint64_t(atomic_clock) - ts
                                               : uint64_t(ts) - atomic_clock;
      // Frames from two capture channels may be up to 1 ms apart.
      if (delta <= 1000)
        return item;
      if (delta <= best) {
        best = delta;
        nearest = item;
      }
    }
    if (timeout_us <= 0)
      return nullptr;
    if (steady_clock::now() >= deadline)
      return nearest;
    con_var.wait_until(lock, deadline);
  }
}

void MoveDetectionFlow::InsertMdResult(std::shared_ptr<MediaBuffer> &buffer) {
  std::shared_ptr<MediaBuffer> retired;
  {
    std::lock_guard<std::mutex> guard(md_results_mtx);
    if (md_results.size() >= 10) {
      retired = std::move(md_results.front());
      md_results.pop_front();
    }
    md_results.push_back(buffer);
  }
  con_var.notify_all();
}

MoveDetectionFlow::MoveDetectionFlow(const char *param) {
  std::list<std::string> parts;
  std::map<std::string, std::string> outer, args;
  int single_ref, initial = 0;
  if (!param || !ParseWrapFlowParams(param, outer, parts) || parts.empty() ||
      !parse_media_param_map(parts.back().c_str(), args) ||
      !ParseInt(args[KEY_MD_SINGLE_REF], single_ref) ||
      (single_ref != 0 && single_ref != 1) ||
      !ParseInt(args[KEY_MD_ORI_WIDTH], ori_width) ||
      !ParseInt(args[KEY_MD_ORI_HEIGHT], ori_height) ||
      !ParseInt(args[KEY_MD_DS_WIDTH], ds_width) ||
      !ParseInt(args[KEY_MD_DS_HEIGHT], ds_height) ||
      !detection::ValidSize(ori_width, ori_height) ||
      !detection::ValidSize(ds_width, ds_height) ||
      !ParseInt(args[KEY_MD_ROI_CNT], roi_cnt) || roi_cnt < 0 ||
      roi_cnt > MaxRegions ||
      (!args[KEY_MD_SENSITIVITY].empty() &&
       !ParseInt(args[KEY_MD_SENSITIVITY], initial)) ||
      initial < 0 || initial > 100) {
    SetError(-EINVAL);
    return;
  }
  auto rule = gen_datatype_rule(outer);
  if (rule.empty() || !REFLECTOR(Flow)::IsMatch(GetFlowName(), rule.c_str())) {
    SetError(-EINVAL);
    return;
  }
  std::vector<ImageRect> rects;
  if (roi_cnt)
    rects = StringToImageRect(args[KEY_MD_ROI_RECT]);
  if (rects.size() != static_cast<size_t>(roi_cnt) ||
      !(roi_in = detection::Regions<ROI_INFO>(rects.data(), roi_cnt, MaxRegions,
                                              ds_width, ds_height))) {
    SetError(-EINVAL);
    return;
  }
  md_ctx = move_detection_init(ori_width, ori_height, ds_width, ds_height,
                               single_ref);
  if (!md_ctx || (initial && move_detection_set_sensitivity(md_ctx, initial))) {
    RKMEDIA_LOGE("MD initialization failed\n");
    SetError(-EINVAL);
    return;
  }

  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.process = md_process;
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::DROPFRONT;
  sm.input_maxcachenum.push_back(3);
  if (!InstallSlotMap(sm, "MDFlow", 20)) {
    SetError(-EINVAL);
    return;
  }
  SetFlowTag("MDFlow");
}

MoveDetectionFlow::~MoveDetectionFlow() {
  StopAllThread();
  if (md_ctx)
    move_detection_deinit(md_ctx);
}

int MoveDetectionFlow::Control(unsigned long request, ...) {
  int ret = 0;
  va_list ap;
  va_start(ap, request);
  switch (request) {
  case S_SUB_REQUEST: {
    auto query = va_arg(ap, SubRequest *);
    if (!query || query->sub_request != GetMotionFlow || !query->arg ||
        query->size != sizeof(MoveDetectionFlow *)) {
      ret = -EINVAL;
      break;
    }
    *static_cast<MoveDetectionFlow **>(query->arg) = this;
    break;
  }
  case S_MD_ROI_ENABLE: {
    std::lock_guard<std::mutex> guard(md_roi_mtx);
    roi_enable = va_arg(ap, int) != 0;
    break;
  }
  case S_MD_SENSITIVITY: {
    int value = va_arg(ap, int);
    if (value < 1 || value > 100) {
      ret = -EINVAL;
      break;
    }
    std::lock_guard<std::mutex> guard(md_roi_mtx);
    sensitivity = value;
    break;
  }
  case S_MD_ROI_RECTS: {
    auto rects = va_arg(ap, ImageRect *);
    int n = va_arg(ap, int);
    auto next =
        detection::Regions<ROI_INFO>(rects, n, MaxRegions, ds_width, ds_height);
    if (!n || !next) {
      ret = -EINVAL;
      break;
    }
    std::lock_guard<std::mutex> guard(md_roi_mtx);
    pending.swap(next);
    pending_count = n;
    break;
  }
  default:
    ret = -EINVAL;
  }
  va_end(ap);
  return ret;
}

DEFINE_FLOW_FACTORY(MoveDetectionFlow, Flow)
// type depends on encoder
const char *FACTORY(MoveDetectionFlow)::ExpectedInputDataType() { return ""; }
const char *FACTORY(MoveDetectionFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
