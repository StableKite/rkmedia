// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "buffer.h"
#include "flow.h"
#include "key_string.h"
#include "link_config.h"
#include "media_reflector.h"
#include "media_type.h"
#include "utils.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <new>

namespace easymedia {

static bool process_buffer(Flow *f, MediaBufferVector &input_vector);

class _API LinkFlow : public Flow {
public:
  LinkFlow(const char *param);
  virtual ~LinkFlow();
  static const char *GetFlowName() { return "link_flow"; }

private:
  friend bool process_buffer(Flow *f, MediaBufferVector &input_vector);

private:
  LinkType link_type_;
  std::string extra_data;
};

LinkFlow::LinkFlow(const char *param) {
  std::map<std::string, std::string> params;
  if (!parse_media_param_map(param, params)) {
    SetError(-EINVAL);
    return;
  }

  const auto &type = params[KEY_INPUTDATATYPE];
  auto matches = [&type](const char *prefix) {
    const size_t n = strlen(prefix);
    return type.size() > n && type.compare(0, n, prefix) == 0;
  };
  if (matches(VIDEO_PREFIX)) {
    link_type_ = LINK_VIDEO;
  } else if (matches(AUDIO_PREFIX)) {
    link_type_ = LINK_AUDIO;
  } else if (matches(IMAGE_PREFIX) || type == IMAGE_GRAY8 || type == IMAGE_GRAY16) {
    link_type_ = LINK_PICTURE;
  } else if (matches(NN_MODEL_PREFIX)) {
    link_type_ = LINK_NNDATA;
    extra_data = type.substr(strlen(NN_MODEL_PREFIX));
  } else {
    SetError(-EINVAL);
    return;
  }

  SetFlowTag("LinkFLow");
  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.process = process_buffer;
  if (!InstallSlotMap(sm, "LinkFLow", 0))
    SetError(-EINVAL);
}

LinkFlow::~LinkFlow() { StopAllThread(); }

bool process_buffer(Flow *f, MediaBufferVector &input_vector) {
  if (!f || input_vector.empty() || !input_vector[0])
    return false;
  auto *flow = static_cast<LinkFlow *>(f);
  const auto &buffer = input_vector[0];

  if (flow->link_type_ == LINK_NNDATA) {
    const auto callback = flow->GetUserCallBackPair();
    if (!callback.second)
      return true;
    if (buffer->GetType() != Type::Image ||
        buffer->GetPixelFormat() == PIX_FMT_NONE)
      return false;
    const auto &results =
        std::static_pointer_cast<ImageBuffer>(buffer)->GetRknnResult();
    const auto count = results.size();
    if (count > INT_MAX || count > SIZE_MAX / sizeof(RknnResult))
      return false;
    std::unique_ptr<RknnResult[]> copy;
    if (count) {
      copy.reset(new (std::nothrow) RknnResult[count]);
      if (!copy)
        return false;
      std::copy(results.begin(), results.end(), copy.get());
    }
    linknndata_s data{static_cast<int>(count),
                      static_cast<time_t>(easymedia::gettimeofday() / 1000),
                      flow->extra_data.c_str(), copy.get()};
    callback.second(callback.first, LINK_NNDATA, &data, 1);
    return true;
  }

  auto *ptr = static_cast<unsigned char *>(buffer->GetPtr());
  const size_t size = buffer->GetValidSize();
  if (size > buffer->GetSize() || size > UINT_MAX || (size && !ptr))
    return false;

  const auto bytes = static_cast<unsigned>(size);
  if (flow->link_type_ == LINK_VIDEO) {
    if (auto handler = flow->GetVideoHandler())
      handler(ptr, bytes, buffer->GetUSTimeStamp(),
              (buffer->GetUserFlag() & MediaBuffer::kIntra) ? 1 : 0);
  } else if (flow->link_type_ == LINK_AUDIO) {
    if (auto handler = flow->GetAudioHandler())
      handler(ptr, bytes, buffer->GetUSTimeStamp());
  } else if (flow->link_type_ == LINK_PICTURE) {
    if (auto handler = flow->GetCaptureHandler())
      handler(ptr, bytes, 0, nullptr);
  }
  return true;
}

DEFINE_FLOW_FACTORY(LinkFlow, Flow)
const char *FACTORY(LinkFlow)::ExpectedInputDataType() { return nullptr; }
const char *FACTORY(LinkFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
