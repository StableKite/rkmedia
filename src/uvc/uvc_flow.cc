// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "uvc_flow.h"
#include "../parse_number.h"

namespace easymedia {

bool do_uvc(Flow *f, MediaBufferVector &input_vector) {
  if (!f || input_vector.empty())
    return false;
  const auto &img_buf = input_vector.front();
  if (!img_buf || img_buf->GetType() != Type::Image ||
      img_buf->GetPixelFormat() == PIX_FMT_NONE ||
      (!img_buf->GetPtr() && !img_buf->IsHwBuffer()) ||
      img_buf->GetValidSize() > img_buf->GetSize() ||
      img_buf->GetValidSize() > INT_MAX)
    return false;
  const auto &info = static_cast<ImageBuffer &>(*img_buf).GetImageInfo();
  const auto flow = static_cast<UvcFlow *>(f);
  const auto format = ConvertToMppPixFmt(info.pix_fmt);
  const int bytes = CalPixFmtSize(info);
  if (format >= MPP_FMT_BUTT || bytes <= 0 ||
      size_t(bytes) > img_buf->GetValidSize() ||
      info.width != flow->uvc_width || info.height != flow->uvc_height ||
      info.vir_width < info.width || info.vir_height < info.height)
    return false;
  mpi_enc_set_format(static_cast<MppFrameFormat>(format));

  uvc_read_camera_buffer(img_buf->GetPtr(), img_buf->GetFD(),
                         img_buf->GetValidSize(), NULL, 0);

  return true;
}

UvcFlow::UvcFlow(const char *param)
    : uvc_event_code(0), uvc_width(0), uvc_height(0) {
  std::list<std::string> separate_list;
  std::map<std::string, std::string> params;

  if (!param || !ParseWrapFlowParams(param, params, separate_list) ||
      separate_list.empty()) {
    RKMEDIA_LOGE("UVC: flow param error!\n");
    SetError(-EINVAL);
    return;
  }

  // check input/output type
  std::string &&rule = gen_datatype_rule(params);
  if (rule.empty()) {
    SetError(-EINVAL);
    return;
  }

  if (!REFLECTOR(Flow)::IsMatch("uvc_flow", rule.c_str())) {
    RKMEDIA_LOGE("Unsupport for uvc_flow : [%s]\n", rule.c_str());
    SetError(-EINVAL);
    return;
  }

  const std::string &md_param_str = separate_list.back();
  std::map<std::string, std::string> uvc_params;
  if (!parse_media_param_map(md_param_str.c_str(), uvc_params)) {
    RKMEDIA_LOGE("UVC: uvc param error!\n");
    SetError(-EINVAL);
    return;
  }

  uvc_format = uvc_params[KEY_UVC_FORMAT];
  if (!ParseInt(uvc_params[KEY_UVC_EVENT_CODE], uvc_event_code) ||
      uvc_event_code < 0 ||
      !ParseInt(uvc_params[KEY_UVC_WIDTH], uvc_width) ||
      !ParseInt(uvc_params[KEY_UVC_HEIGHT], uvc_height) ||
      !CalPixFmtSize(PIX_FMT_NV12, uvc_width, uvc_height) ||
      uvc_format.empty()) {
    SetError(-EINVAL);
    return;
  }

  RKMEDIA_LOGI("UVC: param: uvc_event_code=%d\n", uvc_event_code);
  RKMEDIA_LOGI("UVC: param: uvc_width=%d\n", uvc_width);
  RKMEDIA_LOGI("UVC: param: uvc_height=%d\n", uvc_height);
  RKMEDIA_LOGI("UVC: param: uvc_format=%s\n", uvc_format.c_str());

  SlotMap sm;
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::DROPFRONT;
  sm.input_slots.push_back(0);
  sm.input_maxcachenum.push_back(2);
  sm.fetch_block.push_back(true);
  sm.input_slots.push_back(1);
  sm.input_maxcachenum.push_back(1);
  sm.fetch_block.push_back(false);
  sm.process = do_uvc;
  if (!InstallSlotMap(sm, "UvcFlow", 0)) {
    fprintf(stderr, "Fail to InstallSlotMap, %s\n", "uvc_join");
    SetError(-EINVAL);
    return;
  }
  if (uvc_event_code) {
    uvc_control_run(UVC_CONTROL_LOOP_ONCE);
  } else {
    uvc_control_run(UVC_CONTROL_CHECK_STRAIGHT);
  }
  started = true;
}

UvcFlow::~UvcFlow() {
  AutoPrintLine apl(__func__);
  StopAllThread();
  if (!started)
    return;
  if (uvc_event_code) {
    uvc_control_join(UVC_CONTROL_LOOP_ONCE);
  } else {
    uvc_control_join(UVC_CONTROL_CHECK_STRAIGHT);
  }
}

int UvcFlow::Control(unsigned long int, ...) {
  return -ENOSYS;
}

DEFINE_FLOW_FACTORY(UvcFlow, Flow)
// type depends on encoder
const char *FACTORY(UvcFlow)::ExpectedInputDataType() { return ""; }
const char *FACTORY(UvcFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
