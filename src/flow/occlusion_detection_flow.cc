// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include <occlusion_detect/occlusion_detection.h>

#include "detection.h"
#include "flow.h"
#include "media_reflector.h"
#include "media_type.h"
#include "message.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_ALGO_OD

namespace easymedia {

static constexpr int MaxRegions =
    sizeof(OcclusionDetectEvent::data) / sizeof(OcclusionDetecInfo);

class OcclusionDetectionFlow : public Flow {
public:
  OcclusionDetectionFlow(const char *param);
  ~OcclusionDetectionFlow() override;
  static const char *GetFlowName() { return "occlusion_detec"; }
  int Control(unsigned long request, ...) override;

private:
  static bool Process(Flow *flow, MediaBufferVector &input);
  bool Detect(MediaBuffer *src);
  int width, height;
  od_ctx ctx = nullptr;
  std::unique_ptr<OD_ROI_INFO[]> regions, pending;
  int count = 0, pending_count = 0;
  std::vector<uint8_t> scratch;
  int background_frames = 0;
  std::mutex control;
  int sensitivity = 0;
  bool enabled = true;
  bool update_enable = false, update_sensitivity = false;
};

bool OcclusionDetectionFlow::Process(Flow *flow, MediaBufferVector &input) {
  return !input.empty() && static_cast<OcclusionDetectionFlow *>(flow)->Detect(
                               input.front().get());
}

bool OcclusionDetectionFlow::Detect(MediaBuffer *src) {
  {
    std::lock_guard<std::mutex> guard(control);
    if (pending) {
      regions.swap(pending);
      pending.reset();
      count = pending_count;
    }
    if (update_sensitivity) {
      if (occlusion_set_sensitivity(ctx, sensitivity))
        return false;
      update_sensitivity = false;
    }
    if (update_enable) {
      if (occlusion_detection_enable_switch(ctx, enabled, sensitivity))
        return false;
      update_enable = false;
    }
    if (!enabled)
      return true;
  }

  for (int i = 0; i < count; ++i) {
    regions[i].flag = 1;
    regions[i].occlusion = 0;
  }
  {
    detection::Luma y(src, width, height, scratch);
    if (!y.Get() || occlusion_detection(ctx, y.Get(), regions.get(), count))
      return false;
  }
  OcclusionDetectEvent event{};
  event.img_width = width;
  event.img_height = height;
  for (int i = 0; i < count; ++i) {
    if (regions[i].flag && regions[i].occlusion) {
      auto &out = event.data[event.info_cnt++];
      detection::CopyRect(out, regions[i]);
      out.occlusion = 1;
    }
  }

  // Keep the original calibration interval of 31 clear frames.
  if (background_frames < 31) {
    if (event.info_cnt) {
      background_frames = 0;
      return occlusion_refresh_bg(ctx) == 0;
    }
    ++background_frames;
  } else if (event.info_cnt) {
    DispatchEvent(&event, MSG_FLOW_EVENT_INFO_OCCLUSIONDETECTION,
                  sizeof(event));
  }
  return true;
}

OcclusionDetectionFlow::OcclusionDetectionFlow(const char *param) {
  std::list<std::string> parts;
  std::map<std::string, std::string> outer, args;
  if (!param || !ParseWrapFlowParams(param, outer, parts) || parts.empty() ||
      outer[KEY_NAME] != GetFlowName() ||
      !parse_media_param_map(parts.back().c_str(), args) ||
      !ParseInt(args[KEY_OD_WIDTH], width) ||
      !ParseInt(args[KEY_OD_HEIGHT], height) ||
      !detection::ValidSize(width, height) ||
      !ParseInt(args[KEY_OD_ROI_CNT], count) || count < 0 ||
      count > MaxRegions ||
      (!args[KEY_OD_SENSITIVITY].empty() &&
       !ParseInt(args[KEY_OD_SENSITIVITY], sensitivity)) ||
      sensitivity < 0 || sensitivity > 100) {
    SetError(-EINVAL);
    return;
  }
  auto rule = gen_datatype_rule(outer);
  if (rule.empty() || !REFLECTOR(Flow)::IsMatch(GetFlowName(), rule.c_str())) {
    SetError(-EINVAL);
    return;
  }
  std::vector<ImageRect> rects;
  if (count)
    rects = StringToImageRect(args[KEY_OD_ROI_RECT]);
  if (rects.size() != static_cast<size_t>(count) ||
      !(regions = detection::Regions<OD_ROI_INFO>(rects.data(), count,
                                                  MaxRegions, width, height))) {
    SetError(-EINVAL);
    return;
  }

  ctx = occlusion_detection_init(width, height);
  if (!ctx || (sensitivity && occlusion_set_sensitivity(ctx, sensitivity))) {
    RKMEDIA_LOGE("OD initialization failed\n");
    SetError(-EINVAL);
    return;
  }
  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.process = Process;
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::DROPFRONT;
  sm.input_maxcachenum.push_back(3);
  if (!InstallSlotMap(sm, "ODFlow", 20)) {
    SetError(-EINVAL);
    return;
  }
  SetFlowTag("ODFlow");
}

OcclusionDetectionFlow::~OcclusionDetectionFlow() {
  StopAllThread();
  if (ctx)
    occlusion_detection_deinit(ctx);
}

int OcclusionDetectionFlow::Control(unsigned long request, ...) {
  int ret = 0;
  va_list ap;
  va_start(ap, request);
  switch (request) {
  case S_OD_ROI_ENABLE: {
    std::lock_guard<std::mutex> guard(control);
    enabled = va_arg(ap, int) != 0;
    update_enable = true;
    break;
  }
  case S_OD_ROI_RECTS: {
    auto rects = va_arg(ap, ImageRect *);
    int n = va_arg(ap, int);
    auto next =
        detection::Regions<OD_ROI_INFO>(rects, n, MaxRegions, width, height);
    if (!n || !next) {
      ret = -EINVAL;
      break;
    }
    std::lock_guard<std::mutex> guard(control);
    pending.swap(next);
    pending_count = n;
    break;
  }
  case S_OD_SENSITIVITY: {
    int value = va_arg(ap, int);
    if (value < 1 || value > 100) {
      ret = -EINVAL;
      break;
    }
    std::lock_guard<std::mutex> guard(control);
    sensitivity = value;
    update_sensitivity = true;
    break;
  }
  default:
    ret = -EINVAL;
  }
  va_end(ap);
  return ret;
}

DEFINE_FLOW_FACTORY(OcclusionDetectionFlow, Flow)
// type depends on encoder
const char *FACTORY(OcclusionDetectionFlow)::ExpectedInputDataType() {
  return "";
}
const char *FACTORY(OcclusionDetectionFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
