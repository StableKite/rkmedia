// Copyright 2020 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "../rkap_frame.h"
#include "buffer.h"
#include "filter.h"
extern "C" {
#include <RKAP_3A.h>
}

namespace easymedia {

class AECFilter : public Filter {
public:
  AECFilter(const char *param);
  virtual ~AECFilter();
  static const char *GetFilterName() { return "AEC"; }
  virtual int Process(std::shared_ptr<MediaBuffer> input,
                      std::shared_ptr<MediaBuffer> &output) override;

private:
  SampleInfo info = {};
  std::string param_path;
  RKAP_Handle aec_handle = nullptr;
  std::unique_ptr<short[]> planes;
};

AECFilter::AECFilter(const char *param) {
  std::map<std::string, std::string> params;
  if (!ParseRkapFilter(param, info, params, false)) {
    SetError(-EINVAL);
    return;
  }
  param_path = params[KEY_PATH];
  if (param_path.empty())
    param_path = info.sample_rate == 8000
                     ? "/usr/share/rkap_3a/para/8k/RKAP_3A_Para.bin"
                     : "/usr/share/rkap_3a/para/16k/RKAP_3A_Para.bin";

  if (info.fmt == SAMPLE_FMT_S16) {
    planes.reset(new (std::nothrow) short[2 * info.nb_samples]);
    if (!planes) {
      SetError(-ENOMEM);
      return;
    }
  }

  RKAP_AEC_State state = {};
  state.swSampleRate = info.sample_rate;
  state.swFrameLen = info.nb_samples;
  state.pathPara = param_path.c_str();
  aec_handle = RKAP_3A_Init(&state, AEC_TX_TYPE);
  if (!aec_handle)
    SetError(-EIO);
}

AECFilter::~AECFilter() {
  if (aec_handle)
    RKAP_3A_Destroy(aec_handle);
}

int AECFilter::Process(std::shared_ptr<MediaBuffer> input,
                       std::shared_ptr<MediaBuffer> &output) {
  const size_t size = info.nb_samples * sizeof(short);
  if (!input || !input->GetPtr() || !output ||
      input->GetValidSize() != 2 * size || input->GetSize() < 2 * size)
    return -EINVAL;
  auto storage = MediaBuffer::Alloc2(size);
  if (!storage.GetPtr())
    return -ENOMEM;

  auto samples = static_cast<short *>(input->GetPtr());
  short *mic = planes ? planes.get() : samples;
  short *ref = mic + info.nb_samples;
  if (planes) {
    for (int i = 0; i < info.nb_samples; ++i) {
      mic[i] = samples[2 * i];
      ref[i] = samples[2 * i + 1];
    }
  }
  if (RKAP_3A_Process(aec_handle, mic, ref,
                      static_cast<short *>(storage.GetPtr())) < 0)
    return -EIO;
  const SampleInfo mono = {SAMPLE_FMT_S16, 1, info.sample_rate,
                           info.nb_samples};
  auto dst = std::make_shared<SampleBuffer>(storage, mono);
  dst->SetSamples(info.nb_samples);
  dst->SetUSTimeStamp(input->GetUSTimeStamp());
  output = std::move(dst);
  return 0;
}

#define AEC_PCM                                                                \
  TYPENEAR(AUDIO_PCM_S16)                                                      \
  TYPENEAR(AUDIO_PCM_S16P)

DEFINE_COMMON_FILTER_FACTORY(AECFilter)
const char *FACTORY(AECFilter)::ExpectedInputDataType() { return AEC_PCM; }

// Keep accepting legacy factory requests that omit the output key.
const char *FACTORY(AECFilter)::OutPutDataType() { return nullptr; }
} // namespace easymedia
