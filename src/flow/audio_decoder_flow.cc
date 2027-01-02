// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "../parse_number.h"
#include <cerrno>
#include <climits>

#include "buffer.h"
#include "decoder.h"
#include "flow.h"
#include "media_type.h"
#include "sound.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_ADEC

namespace easymedia {
static bool decode(Flow *f, MediaBufferVector &input_vector);

class AudioDecoderFlow : public Flow {
public:
  AudioDecoderFlow(const char *param);
  virtual ~AudioDecoderFlow() {
    AutoPrintLine apl(__func__);
    StopAllThread();
  }
  static const char *GetFlowName() { return "audio_dec"; }
  int GetInputSize() override;

private:
  std::shared_ptr<AudioDecoder> dec;
  int input_size;

  friend bool decode(Flow *f, MediaBufferVector &input_vector);
};

bool decode(Flow *f, MediaBufferVector &input_vector) {
  auto *af = static_cast<AudioDecoderFlow *>(f);
  if (input_vector.empty() || !input_vector[0])
    return false;
  // SendInput consumes bytes. Other outputs may share the same source.
  auto src = std::make_shared<MediaBuffer>(*input_vector[0]);
  bool drain = !src->IsValid();
  for (;;) {
    size_t before = src->GetValidSize();
    int ret = af->dec->SendInput(drain ? nullptr : src);
    if (ret < 0 && ret != -EAGAIN)
      return false;
    bool produced = false;
    while (auto dst = af->dec->FetchOutput()) {
      if (dst->IsEOF())
        return true;
      if (!af->SetOutput(dst, 0))
        return false;
      produced = true;
    }
    if (!produced &&
        (ret == -EAGAIN || (!drain && before == src->GetValidSize())))
      return false;
    if (ret == -EAGAIN || src->IsValid())
      continue;
    if (drain || !src->IsEOF())
      return true;
    drain = true;
  }
}

AudioDecoderFlow::AudioDecoderFlow(const char *param) {
  std::list<std::string> separate_list;
  std::map<std::string, std::string> params;
  if (!ParseWrapFlowParams(param, params, separate_list) ||
      separate_list.empty()) {
    SetError(-EINVAL);
    return;
  }
  std::string &codec_name = params[KEY_NAME];
  if (codec_name.empty()) {
    RKMEDIA_LOGI("missing codec name\n");
    SetError(-EINVAL);
    return;
  }
  const char *ccodec_name = codec_name.c_str();

  const std::string &dec_param_str = separate_list.back();
  std::map<std::string, std::string> dec_params;

  if (!parse_media_param_map(dec_param_str.c_str(), dec_params)) {
    SetError(-EINVAL);
    return;
  }

  MediaConfig mc = {};
  // Compressed input types are not PCM sample formats. Codecs without a
  // parser (G.711) require the supplied sample rate and channel count.
  auto &info = mc.aud_cfg.sample_info;
  info.fmt = StringToSampleFmt(dec_params[KEY_OUTPUTDATATYPE].c_str());
  if (info.fmt == SAMPLE_FMT_NONE)
    info.fmt = SAMPLE_FMT_S16;
  if ((!dec_params[KEY_CHANNELS].empty() &&
       !ParseInt(dec_params[KEY_CHANNELS], info.channels)) ||
      (!dec_params[KEY_SAMPLE_RATE].empty() &&
       !ParseInt(dec_params[KEY_SAMPLE_RATE], info.sample_rate)) ||
      (!dec_params[KEY_FRAMES].empty() &&
       !ParseInt(dec_params[KEY_FRAMES], info.nb_samples)) ||
      info.channels < 0 || info.sample_rate < 0 || info.nb_samples < 0) {
    SetError(-EINVAL);
    return;
  }
  mc.type = Type::Audio;
  auto decoder = REFLECTOR(Decoder)::Create<AudioDecoder>(
      ccodec_name, dec_param_str.c_str());
  if (!decoder) {
    RKMEDIA_LOGI("Fail to create audio decoder %s<%s>\n", ccodec_name,
                 dec_param_str.c_str());
    SetError(-EINVAL);
    return;
  }

  if (!decoder->InitConfig(mc)) {
    RKMEDIA_LOGI("Fail to init config, %s\n", ccodec_name);
    SetError(-EINVAL);
    return;
  }

  dec = decoder;
  int samples = dec->GetNbSamples();
  auto stride = GetSampleSize(info);
  if (samples < 0 ||
      (samples && stride > static_cast<size_t>(INT_MAX / samples))) {
    SetError(-EINVAL);
    return;
  }
  input_size = static_cast<int>(samples * stride);

  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.output_slots.push_back(0);

  sm.process = decode;
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::BLOCKING;
  sm.input_maxcachenum.push_back(10);
  if (!InstallSlotMap(sm, "AudioDecoderFlow", 40)) {
    RKMEDIA_LOGI("Fail to InstallSlotMap for AudioDecoderFlow\n");
    SetError(-EINVAL);
    return;
  }

  SetFlowTag("AudioDecoderFlow");
}

int AudioDecoderFlow::GetInputSize() { return input_size; }

DEFINE_FLOW_FACTORY(AudioDecoderFlow, Flow)
const char *FACTORY(AudioDecoderFlow)::ExpectedInputDataType() { return ""; }
const char *FACTORY(AudioDecoderFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
