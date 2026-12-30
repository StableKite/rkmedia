// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "../parse_number.h"

#include "buffer.h"
#include "decoder.h"
#include "flow.h"
#include "image.h"
#include "key_string.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_VDEC

namespace easymedia {

static bool do_decode(Flow *f, MediaBufferVector &input_vector);
class VideoDecoderFlow : public Flow {
public:
  VideoDecoderFlow(const char *param);
  virtual ~VideoDecoderFlow() { StopAllThread(); }
  static const char *GetFlowName() { return "video_dec"; }

private:
  std::shared_ptr<Decoder> decoder;
  bool support_async;
  bool is_single_frame_out;

  friend bool do_decode(Flow *f, MediaBufferVector &input_vector);
};

VideoDecoderFlow::VideoDecoderFlow(const char *param)
    : support_async(true), is_single_frame_out(false) {
  std::list<std::string> separate_list;
  std::map<std::string, std::string> params;
  if (!param || !ParseWrapFlowParams(param, params, separate_list) ||
      separate_list.empty()) {
    SetError(-EINVAL);
    return;
  }
  std::string &name = params[KEY_NAME];
  const char *decoder_name = name.c_str();
  const std::string &decode_param = separate_list.back();
  std::map<std::string, std::string> codec_params;
  if (!parse_media_param_map(decode_param.c_str(), codec_params)) {
    SetError(-EINVAL);
    return;
  }
  const auto &split = codec_params[KEY_MPP_SPLIT_MODE];
  const auto &timeout = codec_params[KEY_OUTPUT_TIMEOUT];
  int auto_split = 1, tout = 0;
  if ((!split.empty() && (!ParseInt(split, auto_split) ||
                         (auto_split != 0 && auto_split != 1))) ||
      (!timeout.empty() && !ParseInt(timeout, tout))) {
    SetError(-EINVAL);
    return;
  }
  // Only a blocking MPP decoder must stop after the first output. FFmpeg
  // can return several buffered images, especially when draining at EOF.
  is_single_frame_out = name == "rkmpp" && !auto_split && tout < 0;
  decoder = REFLECTOR(Decoder)::Create<VideoDecoder>(decoder_name,
                                                     decode_param.c_str());
  if (!decoder) {
    RKMEDIA_LOGI("Create decoder %s failed\n", decoder_name);
    SetError(-EINVAL);
    return;
  }
  SlotMap sm;
  int input_maxcachenum = 2;
  ParseParamToSlotMap(params, sm, input_maxcachenum);
  if (sm.thread_model == Model::NONE)
    sm.thread_model = Model::ASYNCCOMMON;
  if (sm.mode_when_full == InputMode::NONE)
    sm.mode_when_full = InputMode::BLOCKING;
  sm.input_slots.push_back(0);
  sm.input_maxcachenum.push_back(input_maxcachenum);
  sm.output_slots.push_back(0);
  sm.process = do_decode;
  if (!InstallSlotMap(sm, "VideoDecoderFlow", -1)) {
    RKMEDIA_LOGI("Fail to InstallSlotMap for VideoDecoderFlow\n");
    SetError(-EINVAL);
    return;
  }

  if (decoder->SendInput(nullptr) < 0 && errno == ENOSYS)
    support_async = false;
  SetFlowTag("VideoDecoderFlow");
}

bool do_decode(Flow *f, MediaBufferVector &input_vector) {
  VideoDecoderFlow *flow = static_cast<VideoDecoderFlow *>(f);
  auto &decoder = flow->decoder;
  if (input_vector.empty())
    return false;
  auto &in = input_vector[0];
  if (!in)
    return false;
  bool ret = true;
  std::shared_ptr<MediaBuffer> output;
  if (flow->support_async) {
    while (flow->IsEnable()) {
      int status = decoder->SendInput(in);
      if (status && status != -EAGAIN)
        return false;
      // FFmpeg cannot accept more packets until pending frames are read.
      bool produced = false;
      while (flow->IsEnable() && (output = decoder->FetchOutput())) {
        if (!flow->SetOutput(output, 0))
          return false;
        produced = true;
        if (flow->is_single_frame_out)
          break;
      }
      if (!status)
        return true;
      if (!produced)
        msleep(5);
    }
    return false;
  } else {
    output = std::make_shared<ImageBuffer>();
    if (decoder->Process(in, output))
      return false;
    ret = flow->SetOutput(output, 0);
  }
  return ret;
}

DEFINE_FLOW_FACTORY(VideoDecoderFlow, Flow)
// TODO!
const char *FACTORY(VideoDecoderFlow)::ExpectedInputDataType() { return ""; }
// TODO!
const char *FACTORY(VideoDecoderFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
