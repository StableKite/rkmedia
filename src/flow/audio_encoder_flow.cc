// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cerrno>
#include <climits>

#include "buffer.h"
#include "encoder.h"
#include "flow.h"
#include "media_type.h"
#include "sound.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_AENC

namespace easymedia {

static bool encode(Flow *f, MediaBufferVector &input_vector);

class AudioEncoderFlow : public Flow {
public:
  AudioEncoderFlow(const char *param);
  virtual ~AudioEncoderFlow() {
    AutoPrintLine apl(__func__);
    StopAllThread();
  }
  static const char *GetFlowName() { return "audio_enc"; }
  int GetInputSize() override;

private:
  std::shared_ptr<AudioEncoder> enc;
  int input_size;

  friend bool encode(Flow *f, MediaBufferVector &input_vector);
};

bool encode(Flow *f, MediaBufferVector &input_vector) {
  auto *af = static_cast<AudioEncoderFlow *>(f);
  if (input_vector.empty() || !input_vector[0])
    return false;
  auto src = input_vector[0];
  bool drain = !src->IsValid();
  for (;;) {
    if (drain) {
      // A typed, zero-length frame also works with the Vorbis adapter.
      auto end = std::make_shared<SampleBuffer>(
          MediaBuffer(), af->enc->GetConfig().aud_cfg.sample_info);
      end->SetSamples(0);
      src = end;
    }
    int ret = af->enc->SendInput(src);
    if (ret < 0 && ret != -EAGAIN)
      return false;
    bool produced = false;
    while (auto dst = af->enc->FetchOutput()) {
      // Vorbis carries the last samples and the EOS marker in one packet.
      if (!dst->IsValid())
        return true;
      if (!af->SetOutput(dst, 0))
        return false;
      if (dst->IsEOF())
        return true;
      produced = true;
    }
    if (ret == -EAGAIN) {
      if (!produced)
        return false;
      continue;
    }
    if (drain || !src->IsEOF())
      return true;
    drain = true;
  }
}

AudioEncoderFlow::AudioEncoderFlow(const char *param) {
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
  // check input/output type
  std::string &&rule = gen_datatype_rule(params);
  if (rule.empty()) {
    SetError(-EINVAL);
    return;
  }

  if (!REFLECTOR(Encoder)::IsMatch(ccodec_name, rule.c_str())) {
    RKMEDIA_LOGI("Unsupport for audio encoder %s : [%s]\n", ccodec_name,
                 rule.c_str());
    SetError(-EINVAL);
    return;
  }

  const std::string &enc_param_str = separate_list.back();
  std::map<std::string, std::string> enc_params;
  if (!parse_media_param_map(enc_param_str.c_str(), enc_params)) {
    SetError(-EINVAL);
    return;
  }
  MediaConfig mc = {};
  if (!ParseMediaConfigFromMap(enc_params, mc) || mc.type != Type::Audio) {
    SetError(-EINVAL);
    return;
  }

  auto encoder = REFLECTOR(Encoder)::Create<AudioEncoder>(
      ccodec_name, enc_param_str.c_str());
  if (!encoder) {
    RKMEDIA_LOGI("Fail to create audio encoder %s<%s>\n", ccodec_name,
                 enc_param_str.c_str());
    SetError(-EINVAL);
    return;
  }

  if (!encoder->InitConfig(mc)) {
    RKMEDIA_LOGI("Fail to init config, %s\n", ccodec_name);
    SetError(-EINVAL);
    return;
  }

  enc = encoder;
  int samples = enc->GetNbSamples();
  auto stride = GetSampleSize(mc.aud_cfg.sample_info);
  if (samples < 0 ||
      (samples && stride > static_cast<size_t>(INT_MAX / samples))) {
    SetError(-EINVAL);
    return;
  }
  input_size = static_cast<int>(samples * stride);

  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.output_slots.push_back(0);

  sm.process = encode;
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::DROPFRONT;
  sm.input_maxcachenum.push_back(3);
  if (!InstallSlotMap(sm, "AudioEncoderFlow", 40)) {
    RKMEDIA_LOGI("Fail to InstallSlotMap for AudioEncoderFlow\n");
    SetError(-EINVAL);
    return;
  }

  SetFlowTag("AudioEncoderFlow");
}

int AudioEncoderFlow::GetInputSize() { return input_size; }

DEFINE_FLOW_FACTORY(AudioEncoderFlow, Flow)
// type depends on encoder
const char *FACTORY(AudioEncoderFlow)::ExpectedInputDataType() { return ""; }
const char *FACTORY(AudioEncoderFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
