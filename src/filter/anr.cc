// Copyright 2020 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "../rkap_frame.h"
#include "buffer.h"
#include "filter.h"
#include <atomic>
extern "C" {
#include <RKAP_ANR.h>
}

namespace easymedia {

class ANRFilter : public Filter {
public:
  ANRFilter(const char *param);
  virtual ~ANRFilter();
  static const char *GetFilterName() { return "ANR"; }
  virtual int Process(std::shared_ptr<MediaBuffer> input,
                      std::shared_ptr<MediaBuffer> &output) override;
  virtual int IoCtrl(unsigned long int request, ...) override;

private:
  SampleInfo info = {};
  std::atomic<bool> anr_on{true};
  RKAP_Handle anr_handle = nullptr;
};

ANRFilter::ANRFilter(const char *param) {
  std::map<std::string, std::string> params;
  if (!ParseRkapFilter(param, info, params, true)) {
    SetError(-EINVAL);
    return;
  }
  RKAP_ANR_State state = {};
  state.swSampleRate = info.sample_rate;
  state.swFrameLen = info.nb_samples;
  state.fGmin = -30;
  state.fNoiseFactor = 0.98f;
  anr_handle = RKAP_ANR_Init(&state);
  if (!anr_handle)
    SetError(-EIO);
}

ANRFilter::~ANRFilter() {
  if (anr_handle)
    RKAP_ANR_Destroy(anr_handle);
}

int ANRFilter::Process(std::shared_ptr<MediaBuffer> input,
                       std::shared_ptr<MediaBuffer> &output) {
  const size_t size = info.nb_samples * sizeof(short);
  if (!input || !input->GetPtr() || !output || input->GetValidSize() != size ||
      input->GetSize() < size)
    return -EINVAL;
  auto storage = MediaBuffer::Alloc2(size);
  if (!storage.GetPtr())
    return -ENOMEM;

  if (anr_on) {
    if (RKAP_ANR_Process(anr_handle, static_cast<short *>(input->GetPtr()),
                         static_cast<short *>(storage.GetPtr())) < 0)
      return -EIO;
  } else {
    memcpy(storage.GetPtr(), input->GetPtr(), size);
  }

  auto dst = std::make_shared<SampleBuffer>(storage, info);
  dst->SetSamples(info.nb_samples);
  dst->SetUSTimeStamp(input->GetUSTimeStamp());
  output = std::move(dst);
  return 0;
}

int ANRFilter::IoCtrl(unsigned long int request, ...) {
  va_list vl;
  va_start(vl, request);
  void *arg = va_arg(vl, void *);
  va_end(vl);

  if (!arg)
    return -1;

  int ret = 0;
  switch (request) {
  case S_ANR_ON:
    anr_on = *((int *)arg);
    break;
  case G_ANR_ON:
    *((int *)arg) = anr_on;
    break;
  default:
    ret = -1;
    break;
  }
  return ret;
}

DEFINE_COMMON_FILTER_FACTORY(ANRFilter)
const char *FACTORY(ANRFilter)::ExpectedInputDataType() {
  return AUDIO_PCM_S16;
}

const char *FACTORY(ANRFilter)::OutPutDataType() { return AUDIO_PCM_S16; }
} // namespace easymedia
