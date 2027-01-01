// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <climits>
#include <cstring>
#include <mutex>
#include <sstream>

#include "../parse_number.h"

#include "encoder.h"
#include "flow.h"

#include "buffer.h"
#include "media_type.h"

#ifdef RK_MOVE_DETECTION
#include "../motion_metadata.h"
#include "move_detection_flow.h"
#endif

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_VENC

namespace easymedia {

static bool encode(Flow *f, MediaBufferVector &input_vector);

class VideoEncoderFlow : public Flow {
public:
  VideoEncoderFlow(const char *param);
  virtual ~VideoEncoderFlow() {
    AutoPrintLine apl(__func__);
    StopAllThread();
  }
  static const char *GetFlowName() { return "video_enc"; }
  int Control(unsigned long int request, ...) override;
  void Dump(std::string &dump_info) override;

private:
  std::shared_ptr<VideoEncoder> enc;
  std::mutex config_mutex;
  bool extra_output = false;
  bool packet_encoder = false;
  bool EncodePackets(const std::shared_ptr<MediaBuffer> &input);
#ifdef RK_MOVE_DETECTION
  std::mutex detector_mutex;
  std::shared_ptr<MoveDetectionFlow> detector;
#endif
  friend bool encode(Flow *f, MediaBufferVector &input_vector);
};

#ifdef RK_MOVE_DETECTION
static int MotionTimeout(const MediaConfig &config) {
  // Reserve 12 ms for encoding, as in the original SmartP path.
  const auto &v = config.vid_cfg;
  const int num = v.frame_rate > 0 ? v.frame_rate : 30;
  const int den =
      v.frame_rate > 0 && v.frame_rate_den > 0 ? v.frame_rate_den : 1;
  const int64_t delay = 1000000LL * den / num - 12000;
  return delay <= 0 ? 0 : delay > INT_MAX ? INT_MAX : static_cast<int>(delay);
}
#endif

bool VideoEncoderFlow::EncodePackets(const std::shared_ptr<MediaBuffer> &input) {
  while (IsEnable()) {
    const int status = enc->SendInput(input);
    if (status && status != -EAGAIN)
      return false;
    bool produced = false;
    while (IsEnable()) {
      auto packet = enc->FetchOutput();
      if (!packet) {
        if (errno && errno != EAGAIN)
          return false;
        break;
      }
      if (!SetOutput(packet, 0))
        return false;
      if (packet->IsEOF())
        return true;
      produced = true;
    }
    if (!status)
      return true;
    // Retry an unaccepted input only after making space in the codec.
    if (!produced)
      return false;
  }
  return false;
}

bool encode(Flow *f, MediaBufferVector &input_vector) {
  if (input_vector.empty() || !input_vector.front())
    return false;
  auto vf = static_cast<VideoEncoderFlow *>(f);
  auto &enc = vf->enc;
  auto src = input_vector.front();
  if (vf->packet_encoder)
    return vf->EncodePackets(src);
  auto dst = std::make_shared<MediaBuffer>();
  std::shared_ptr<MediaBuffer> extra_dst;
  if (vf->extra_output)
    extra_dst = std::make_shared<MediaBuffer>();

#ifdef RK_MOVE_DETECTION
  std::shared_ptr<MoveDetectionFlow> detector;
  {
    std::lock_guard<std::mutex> guard(vf->detector_mutex);
    detector = vf->detector;
  }
  if (detector && src->GetType() == Type::Image &&
      src->GetPixelFormat() != PIX_FMT_NONE) {
    int enabled = 0;
    enc->QueryChange(VideoEncoder::kMoveDetectionFlow, &enabled,
                     sizeof(enabled));
    if (enabled) {
      auto result = detector->LookForMdResult(src->GetAtomicClock(),
                                              MotionTimeout(enc->GetConfig()));
      if (result && result->GetPtr() &&
          result->GetValidSize() >= sizeof(INFO_LIST) &&
          result->GetValidSize() <= result->GetSize()) {
        // Other sinks can receive the same frame. Give MPP its own metadata
        // while sharing the original pixels, descriptor and buffer owner.
        src = WithMotionResult(std::static_pointer_cast<ImageBuffer>(src),
                               result);
      }
    }
  }
#endif

  {
    // MPP applies queued configuration changes inside Process. Dump must
    // take a consistent snapshot and callbacks may call Dump themselves.
    std::lock_guard<std::mutex> guard(vf->config_mutex);
    if (enc->Process(src, dst, extra_dst) != 0 || !dst)
      return false;
  }

  bool ret = true;
  // Rate conversion may consume an input without producing a packet.
  if (dst->GetValidSize() > 0) {
#ifdef RKMEDIA_TIMESTAMP_DEBUG
    // Pass TsNodeInfo to new buffer.
    dst->TimeStampCopy(src);
#endif // RKMEDIA_TIMESTAMP_DEBUG
    ret = vf->SetOutput(dst, 0);
    if (vf->extra_output)
      ret &= vf->SetOutput(extra_dst, 1);
  }

  return ret;
}

VideoEncoderFlow::VideoEncoderFlow(const char *param) {
  std::list<std::string> separate_list;
  std::map<std::string, std::string> params;
  if (!param || !ParseWrapFlowParams(param, params, separate_list) ||
      separate_list.empty()) {
    SetError(-EINVAL);
    return;
  }
  const auto &codec_name = params[KEY_NAME];
  packet_encoder = codec_name == "ffmpeg_vid";
  int extra_merge = 0;
  const auto &merge = params[KEY_NEED_EXTRA_MERGE];
  if (!merge.empty() && !ParseInt(merge, extra_merge)) {
    SetError(-EINVAL);
    return;
  }

  const char *ccodec_name = codec_name.c_str();
  // check input/output type
  auto rule = gen_datatype_rule(params);
  if (rule.empty()) {
    SetError(-EINVAL);
    return;
  }
  if (!REFLECTOR(Encoder)::IsMatch(ccodec_name, rule.c_str())) {
    RKMEDIA_LOGI("Unsupport for video encoder %s : [%s]\n", ccodec_name,
                 rule.c_str());
    SetError(-EINVAL);
    return;
  }

  std::string &enc_param_str = separate_list.back();
  std::map<std::string, std::string> enc_params;

  if (!parse_media_param_map(enc_param_str.c_str(), enc_params)) {
    SetError(-EINVAL);
    return;
  }
  if (enc_params[KEY_INPUTDATATYPE].empty())
    enc_params[KEY_INPUTDATATYPE] = params[KEY_INPUTDATATYPE];
  if (packet_encoder &&
      (params[KEY_NEED_EXTRA_OUTPUT] == "y" ||
       !enc_params[KEY_ROI_REGIONS].empty() ||
       enc_params[KEY_INPUTDATATYPE] != params[KEY_INPUTDATATYPE] ||
       (!enc_params[KEY_OUTPUTDATATYPE].empty() &&
        enc_params[KEY_OUTPUTDATATYPE] != params[KEY_OUTPUTDATATYPE]))) {
    SetError(-EINVAL);
    return;
  }
  if (enc_params[KEY_OUTPUTDATATYPE].empty()) {
    enc_params[KEY_OUTPUTDATATYPE] = params[KEY_OUTPUTDATATYPE];
    if (!enc_param_str.empty() && enc_param_str.back() != '\n')
      enc_param_str += '\n';
    PARAM_STRING_APPEND(enc_param_str, KEY_OUTPUTDATATYPE,
                        enc_params[KEY_OUTPUTDATATYPE]);
  }

  MediaConfig mc = {};
  if (!ParseMediaConfigFromMap(enc_params, mc)) {
    SetError(-EINVAL);
    return;
  }

  auto encoder = REFLECTOR(Encoder)::Create<VideoEncoder>(
      ccodec_name, enc_param_str.c_str());
  if (!encoder) {
    RKMEDIA_LOGI("Fail to create video encoder %s<%s>\n", ccodec_name,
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
  const auto &roi = enc_params[KEY_ROI_REGIONS];
  if (!roi.empty()) {
    auto regions = StringToRoiRegions(roi);
    if (regions.empty() || regions.size() > INT_MAX / sizeof(EncROIRegion)) {
      SetError(-EINVAL);
      return;
    }
    const size_t size = regions.size() * sizeof(EncROIRegion);
    auto buffer = std::make_shared<ParameterBuffer>(size);
    if (!buffer->GetPtr()) {
      SetError(-ENOMEM);
      return;
    }
    memcpy(buffer->GetPtr(), regions.data(), size);
    enc->RequestChange(VideoEncoder::kROICfgChange, std::move(buffer));
  }

  SlotMap sm;
  sm.input_slots.push_back(0);
  sm.output_slots.push_back(0);
  if (params[KEY_NEED_EXTRA_OUTPUT] == "y") {
    extra_output = true;
    sm.output_slots.push_back(1);
  }
  sm.process = encode;
  sm.thread_model = Model::ASYNCCOMMON;
  sm.mode_when_full = InputMode::DROPFRONT;
  int limit = 3;
  if (packet_encoder) {
    ParseParamToSlotMap(params, sm, limit);
    if (sm.thread_model == Model::NONE)
      sm.thread_model = Model::ASYNCCOMMON;
    if (sm.thread_model == Model::ASYNCATOMIC) {
      // A timer can repeat a frame and keep only the last drained packet.
      SetError(-EINVAL);
      return;
    }
    if (sm.mode_when_full == InputMode::NONE)
      sm.mode_when_full = InputMode::BLOCKING;
  }
  sm.input_maxcachenum.push_back(limit);
  SetFlowTag("VideoEncoderFlow");
  if (!InstallSlotMap(sm, "VideoEncoderFlow", 40)) {
    RKMEDIA_LOGI("Fail to InstallSlotMap, %s\n", ccodec_name);
    SetError(-EINVAL);
    return;
  }
  const auto &type = enc_params[KEY_OUTPUTDATATYPE];
  auto data = enc->GetExtraData();
  if (!data || !data->GetPtr() || !data->GetValidSize() ||
      data->GetValidSize() > data->GetSize() ||
      (type != VIDEO_H264 && type != VIDEO_H265))
    return;
  if (extra_merge) {
    // The header can remain downstream after the codec replaces its storage.
    auto header =
        std::make_shared<MediaBuffer>(data->GetPtr(), data->GetValidSize());
    header->SetUserData(data);
    header->SetValidSize(data->GetValidSize());
    header->SetUserFlag(MediaBuffer::kExtraIntra);
    SetOutput(header, 0);
  } else {
    auto split = type == VIDEO_H264 ? split_h264_separate : split_h265_separate;
    auto headers = split(static_cast<const uint8_t *>(data->GetPtr()),
                         data->GetValidSize(), gettimeofday());
    for (auto &header : headers)
      SetOutput(header, 0);
  }
  if (extra_output)
    SetOutput(nullptr, 1);
}

int VideoEncoderFlow::Control(unsigned long int request, ...) {
  if (packet_encoder || request == S_SUB_REQUEST)
    return -ENOTSUP;
  va_list ap;
  va_start(ap, request);
  auto value_ptr = va_arg(ap, std::shared_ptr<ParameterBuffer> *);
  va_end(ap);
  if (!value_ptr || !*value_ptr)
    return -EINVAL;
  auto value = *value_ptr;

  if (request == VideoEncoder::kOSDDataChange &&
      (!value->GetPtr() || value->GetSize() < sizeof(OsdRegionData)))
    return -EINVAL;
#ifdef RK_MOVE_DETECTION
  if (request == VideoEncoder::kMoveDetectionFlow) {
    if (!value->GetPtr() || value->GetSize() != sizeof(Flow *))
      return -EINVAL;
    Flow *flow;
    memcpy(&flow, value->GetPtr(), sizeof(flow));
    std::shared_ptr<MoveDetectionFlow> next;
    if (flow) {
      MoveDetectionFlow *md = nullptr;
      if (flow->SubControl(MoveDetectionFlow::GetMotionFlow, &md, sizeof(md)) ||
          md != flow)
        return -EINVAL;
      // The public helper retains the detector in the parameter's owner.
      next = std::shared_ptr<MoveDetectionFlow>(value, md);
    } else {
      // MPP uses a null payload to switch back to default rate control.
      value = std::make_shared<ParameterBuffer>(0);
    }
    std::lock_guard<std::mutex> guard(detector_mutex);
    detector.swap(next);
    enc->RequestChange(request, std::move(value));
    return 0;
  }
#endif
  enc->RequestChange(request, std::move(value));
  return 0;
}

void VideoEncoderFlow::Dump(std::string &dump_info) {
  DumpBase(dump_info);
  MediaConfig mc = {};
  {
    std::lock_guard<std::mutex> guard(config_mutex);
    mc = enc->GetConfig();
  }
  const bool jpeg = mc.type == Type::Image;
  const auto &v = mc.vid_cfg;
  const auto &img = jpeg ? mc.img_cfg : v.image_cfg;
  const auto &info = img.image_info;
  const auto *fmt = PixFmtToString(info.pix_fmt);
  const char *codec = jpeg                                ? "JPEG"
                      : img.codec_type == CODEC_TYPE_H264 ? "H264"
                      : img.codec_type == CODEC_TYPE_H265 ? "H265"
                                                          : "MJPEG";
  std::ostringstream out;
  out << "#Dump Flow(" << GetFlowTag() << ") advanced info:\r\n"
      << "  Name:" << GetFlowName() << "\r\n"
      << "  CodecType: " << codec << "\r\n"
      << "  Input: " << info.width << "(" << info.vir_width << ")x"
      << info.height << "(" << info.vir_height
      << ") fmt:" << (fmt ? fmt : "unknown") << "\r\n";
  if (jpeg) {
    out << "  Qfactor:" << img.qfactor << "\r\n";
  } else {
    out << "  QpArray: init:" << v.qp_init << " min:" << v.qp_min
        << ", max:" << v.qp_max << ", step:" << v.qp_step
        << ", min_i:" << v.qp_min_i << ", max_i:" << v.qp_max_i << "\r\n"
        << "  BitRate: target:" << v.bit_rate << ", min:" << v.bit_rate_min
        << ", max:" << v.bit_rate_max << "\r\n"
        << "  FrameRate: in:" << v.frame_in_rate << "/" << v.frame_in_rate_den
        << ", out:" << v.frame_rate << "/" << v.frame_rate_den << "\r\n"
        << "  GopSize: " << v.gop_size << "\r\n"
        << "  RcQuality: " << (v.rc_quality ? v.rc_quality : "default")
        << "\r\n"
        << "  RcMode: " << (v.rc_mode ? v.rc_mode : "default") << "\r\n"
        << "  FullRange: " << (v.full_range ? "Enable" : "Disable") << "\r\n";
    if (img.codec_type == CODEC_TYPE_H264)
      out << "  Trans8x8: " << (v.trans_8x8 ? "Enable" : "Disable") << "\r\n"
          << "  H264Level: " << v.level << "\r\n"
          << "  H264Profile: " << v.profile << "\r\n";
  }
  dump_info.append(out.str());
}

DEFINE_FLOW_FACTORY(VideoEncoderFlow, Flow)
// type depends on encoder
const char *FACTORY(VideoEncoderFlow)::ExpectedInputDataType() { return ""; }
const char *FACTORY(VideoEncoderFlow)::OutPutDataType() { return ""; }

} // namespace easymedia
