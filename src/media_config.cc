// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "media_config.h"

#include <climits>
#include <cmath>
#include <cstring>
#include "platform.h"

#include "encoder.h"
#include "key_string.h"
#include "media_type.h"
#include "parse_number.h"
#include "utils.h"

namespace easymedia {

const char *rc_quality_strings[7] = {KEY_LOWEST, KEY_LOWER, KEY_LOW,
                                     KEY_MEDIUM, KEY_HIGH,  KEY_HIGHER,
                                     KEY_HIGHEST};

const char *rc_mode_strings[4] = {KEY_VBR, KEY_CBR, KEY_FIXQP, KEY_AVBR};

static const char *convert2constchar(const std::string &s, const char *array[],
                                     size_t array_len) {
  for (size_t i = 0; i < array_len; i++)
    if (EqualIgnoreCase(s.c_str(), array[i]))
      return array[i];
  return nullptr;
}

const char *ConvertRcQuality(const std::string &s) {
  return convert2constchar(s, rc_quality_strings,
                           ARRAY_ELEMS(rc_quality_strings));
}

const char *ConvertRcMode(const std::string &s) {
  return convert2constchar(s, rc_mode_strings, ARRAY_ELEMS(rc_mode_strings));
}

static bool ParseRate(const std::string &text, int &num, int &den) {
  const auto slash = text.find('/');
  if (slash == std::string::npos || !ParseInt(text.substr(0, slash), num) ||
      !ParseInt(text.substr(slash + 1), den) || num < 0 || den < 0)
    return false;
  // A zero-initialized denominator historically meant an integer rate.
  // Leave 0/0 intact for encoders that supply their own default.
  if (num && !den)
    den = 1;
  return true;
}

static bool OptionalInt(const std::string &text, int &value) {
  if (!text.empty())
    return ParseInt(text, value);
  value = 0;
  return true;
}

static bool ParseConfig(std::map<std::string, std::string> &values,
                        MediaConfig &mc) {
  const ParameterView params(values);
  std::string value = params[KEY_OUTPUTDATATYPE];
  if (value.empty()) {
    RKMEDIA_LOGE("%s: miss %s\n", __func__, KEY_OUTPUTDATATYPE);
    return false;
  }
  bool image_in = string_start_withs(value, IMAGE_PREFIX);
  bool video_in = string_start_withs(value, VIDEO_PREFIX);
  bool audio_in = string_start_withs(value, AUDIO_PREFIX);
  if (!image_in && !video_in && !audio_in) {
    RKMEDIA_LOGE("%s: unsupport outtype %s\n", __func__, value.c_str());
    return false;
  }
  ImageInfo info = {};
  CodecType codec_type = StringToCodecType(value.c_str());
  if (codec_type == CODEC_TYPE_NONE) {
    RKMEDIA_LOGE("%s: unsupport outtype %s\n", __func__, value.c_str());
    return false;
  }

  if (image_in || video_in) {
    if (!ParseImageInfoFromMap(values, info))
      return false;
    ImageConfig &img_cfg = video_in ? mc.vid_cfg.image_cfg : mc.img_cfg;
    if (!OptionalInt(params[KEY_RECT_X], img_cfg.rect_info.x) ||
        !OptionalInt(params[KEY_RECT_Y], img_cfg.rect_info.y) ||
        !OptionalInt(params[KEY_RECT_W], img_cfg.rect_info.w) ||
        !OptionalInt(params[KEY_RECT_H], img_cfg.rect_info.h))
      return false;
  } else {
    // audio
    AudioConfig &aud_cfg = mc.aud_cfg;
    if (!ParseSampleInfoFromMap(values, aud_cfg.sample_info))
      return false;
    CHECK_EMPTY(value, params, KEY_COMPRESS_BITRATE)
    if (!ParseInt(value, aud_cfg.bit_rate) || aud_cfg.bit_rate < 0)
      return false;
    CHECK_EMPTY(value, params, KEY_FLOAT_QUALITY)
    char *end = nullptr;
    errno = 0;
    aud_cfg.quality = std::strtof(value.c_str(), &end);
    if (errno || !ParsedEntireValue(value, end) ||
        !std::isfinite(aud_cfg.quality))
      return false;
    aud_cfg.codec_type = codec_type;
    mc.type = Type::Audio;
    return true;
  }
  if (image_in) {
    ImageConfig &img_cfg = mc.img_cfg;
    img_cfg.image_info = info;
    if (!OptionalInt(params[KEY_JPEG_QFACTOR], img_cfg.qfactor))
      return false;
    img_cfg.codec_type = codec_type;
    mc.type = Type::Image;

    // The existing JPEG control path reads rotation from the video config.
    VideoConfig &vid_cfg = mc.vid_cfg;
    if (!OptionalInt(params[KEY_ROTATION], vid_cfg.rotation))
      return false;
  } else if (video_in) {
    VideoConfig &vid_cfg = mc.vid_cfg;
    ImageConfig &img_cfg = vid_cfg.image_cfg;
    img_cfg.image_info = info;
    img_cfg.codec_type = codec_type;
    if (!OptionalInt(params[KEY_JPEG_QFACTOR], img_cfg.qfactor) ||
        !OptionalInt(params[KEY_COMPRESS_QP_INIT], vid_cfg.qp_init) ||
        !OptionalInt(params[KEY_COMPRESS_QP_STEP], vid_cfg.qp_step) ||
        !OptionalInt(params[KEY_COMPRESS_QP_MIN], vid_cfg.qp_min) ||
        !OptionalInt(params[KEY_COMPRESS_QP_MAX], vid_cfg.qp_max) ||
        !OptionalInt(params[KEY_COMPRESS_BITRATE], vid_cfg.bit_rate) ||
        !OptionalInt(params[KEY_COMPRESS_BITRATE_MIN], vid_cfg.bit_rate_min) ||
        !OptionalInt(params[KEY_COMPRESS_BITRATE_MAX], vid_cfg.bit_rate_max) ||
        !OptionalInt(params[KEY_COMPRESS_QP_MAX_I], vid_cfg.qp_max_i) ||
        !OptionalInt(params[KEY_COMPRESS_QP_MIN_I], vid_cfg.qp_min_i) ||
        !OptionalInt(params[KEY_H264_TRANS_8x8], vid_cfg.trans_8x8) ||
        !OptionalInt(params[KEY_LEVEL], vid_cfg.level) ||
        !OptionalInt(params[KEY_VIDEO_GOP], vid_cfg.gop_size) ||
        !OptionalInt(params[KEY_PROFILE], vid_cfg.profile) ||
        !OptionalInt(params[KEY_FULL_RANGE], vid_cfg.full_range) ||
        !OptionalInt(params[KEY_REF_FRM_CFG], vid_cfg.ref_frm_cfg) ||
        !OptionalInt(params[KEY_ROTATION], vid_cfg.rotation))
      return false;

    if (!ParseRate(params[KEY_FPS], vid_cfg.frame_rate,
                   vid_cfg.frame_rate_den) ||
        !ParseRate(params[KEY_FPS_IN], vid_cfg.frame_in_rate,
                   vid_cfg.frame_in_rate_den))
      return false;

    const std::string rc_q = params[KEY_COMPRESS_RC_QUALITY];
    if (rc_q.empty())
      vid_cfg.rc_quality = NULL;
    else
      vid_cfg.rc_quality = ConvertRcQuality(rc_q);

    const std::string rc_m = params[KEY_COMPRESS_RC_MODE];
    if (rc_m.empty())
      vid_cfg.rc_mode = NULL;
    else
      vid_cfg.rc_mode = ConvertRcMode(rc_m);

    mc.type = Type::Video;
  }
  return true;
}

bool ParseMediaConfigFromMap(std::map<std::string, std::string> &params,
                             MediaConfig &mc) {
  MediaConfig parsed = {};
  if (!ParseConfig(params, parsed))
    return false;
  mc = parsed;
  return true;
}

// Each ROI has nine fields. Reject an invalid list as a whole, before
// narrowing coordinates and signed QP values to the public field widths.
std::vector<EncROIRegion> StringToRoiRegions(const std::string &text) {
  std::vector<EncROIRegion> result;
  auto pos = text.find_first_not_of(" \t\r\n");
  while (pos != std::string::npos) {
    if (text[pos++] != '(')
      return {};
    int fields[9];
    for (int i = 0; i < 9; ++i) {
      auto end = text.find(i == 8 ? ')' : ',', pos);
      if (end == std::string::npos ||
          !ParseInt(text.substr(pos, end - pos), fields[i]))
        return {};
      if (i == 5) {
        if (fields[i] < INT16_MIN || fields[i] > INT16_MAX)
          return {};
      } else if (fields[i] < 0 ||
                 fields[i] > (i < 7 ? UINT16_MAX : UINT8_MAX)) {
        return {};
      }
      pos = end + 1;
    }
    EncROIRegion region = {};
    region.x = fields[0];
    region.y = fields[1];
    region.w = fields[2];
    region.h = fields[3];
    region.intra = fields[4];
    region.quality = fields[5];
    region.qp_area_idx = fields[6];
    region.area_map_en = fields[7];
    region.abs_qp_en = fields[8];
    result.push_back(region);
    pos = text.find_first_not_of(" \t\r\n,", pos);
  }
  return result;
}

std::string to_param_string(const ImageConfig &img_cfg) {
  std::string ret = to_param_string(img_cfg.image_info);
  const auto &rect = img_cfg.rect_info;
  if (rect.x || rect.y || rect.w || rect.h) {
    PARAM_STRING_APPEND_TO(ret, KEY_RECT_X, rect.x);
    PARAM_STRING_APPEND_TO(ret, KEY_RECT_Y, rect.y);
    PARAM_STRING_APPEND_TO(ret, KEY_RECT_W, rect.w);
    PARAM_STRING_APPEND_TO(ret, KEY_RECT_H, rect.h);
  }
  PARAM_STRING_APPEND_TO(ret, KEY_JPEG_QFACTOR, img_cfg.qfactor);
  PARAM_STRING_APPEND_TO(ret, KEY_CODECTYPE, img_cfg.codec_type);
  return ret;
}

std::string to_param_string(const VideoConfig &vid_cfg) {
  const ImageConfig &img_cfg = vid_cfg.image_cfg;
  std::string ret = to_param_string(img_cfg);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_QP_INIT, vid_cfg.qp_init);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_QP_STEP, vid_cfg.qp_step);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_QP_MIN, vid_cfg.qp_min);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_QP_MAX, vid_cfg.qp_max);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_BITRATE, vid_cfg.bit_rate);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_BITRATE_MAX, vid_cfg.bit_rate_max);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_BITRATE_MIN, vid_cfg.bit_rate_min);
  const auto rate = [](int num, int den) {
    return std::to_string(num) + "/" + std::to_string(num && !den ? 1 : den);
  };
  PARAM_STRING_APPEND(ret, KEY_FPS,
                      rate(vid_cfg.frame_rate, vid_cfg.frame_rate_den));
  PARAM_STRING_APPEND(ret, KEY_FPS_IN,
                      rate(vid_cfg.frame_in_rate, vid_cfg.frame_in_rate_den));
  PARAM_STRING_APPEND_TO(ret, KEY_LEVEL, vid_cfg.level);
  PARAM_STRING_APPEND_TO(ret, KEY_VIDEO_GOP, vid_cfg.gop_size);
  PARAM_STRING_APPEND_TO(ret, KEY_PROFILE, vid_cfg.profile);
  if (vid_cfg.rc_quality)
    PARAM_STRING_APPEND(ret, KEY_COMPRESS_RC_QUALITY, vid_cfg.rc_quality);
  if (vid_cfg.rc_mode)
    PARAM_STRING_APPEND(ret, KEY_COMPRESS_RC_MODE, vid_cfg.rc_mode);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_QP_MAX_I, vid_cfg.qp_max_i);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_QP_MIN_I, vid_cfg.qp_min_i);
  PARAM_STRING_APPEND_TO(ret, KEY_H264_TRANS_8x8, vid_cfg.trans_8x8);
  PARAM_STRING_APPEND_TO(ret, KEY_FULL_RANGE, vid_cfg.full_range);
  PARAM_STRING_APPEND_TO(ret, KEY_REF_FRM_CFG, vid_cfg.ref_frm_cfg);
  PARAM_STRING_APPEND_TO(ret, KEY_ROTATION, vid_cfg.rotation);
  return ret;
}

std::string to_param_string(const AudioConfig &aud_cfg) {
  std::string ret = to_param_string(aud_cfg.sample_info);
  PARAM_STRING_APPEND_TO(ret, KEY_COMPRESS_BITRATE, aud_cfg.bit_rate);
  PARAM_STRING_APPEND_TO(ret, KEY_FLOAT_QUALITY, aud_cfg.quality);
  PARAM_STRING_APPEND_TO(ret, KEY_CODECTYPE, aud_cfg.codec_type);
  return ret;
}

std::string to_param_string(const MediaConfig &mc,
                            const std::string &out_type) {
  std::string ret;
  MediaConfig mc_temp = mc;
  bool image_in = string_start_withs(out_type, IMAGE_PREFIX);
  bool video_in = string_start_withs(out_type, VIDEO_PREFIX);
  bool audio_in = string_start_withs(out_type, AUDIO_PREFIX);
  if (!image_in && !video_in && !audio_in) {
    RKMEDIA_LOGE("unsupport outtype %s\n", out_type.c_str());
    return ret;
  }

  PARAM_STRING_APPEND(ret, KEY_OUTPUTDATATYPE, out_type);
  if (image_in) {
    mc_temp.img_cfg.codec_type = StringToCodecType(out_type.c_str());
    ret.append(to_param_string(mc_temp.img_cfg));
  }

  if (video_in) {
    mc_temp.vid_cfg.image_cfg.codec_type = StringToCodecType(out_type.c_str());
    ret.append(to_param_string(mc_temp.vid_cfg));
  }

  if (audio_in) {
    mc_temp.aud_cfg.codec_type = StringToCodecType(out_type.c_str());
    ret.append(to_param_string(mc_temp.aud_cfg));
  }

  return ret;
}

std::string get_video_encoder_config_string(const ImageInfo &info,
                                            const VideoEncoderCfg &cfg) {
  if (!cfg.type || !*cfg.type || info.width <= 0 || info.height <= 0 ||
      info.vir_width < info.width || info.vir_height < info.height ||
      !CalPixFmtSize(info) || cfg.max_bps > INT_MAX)
    return {};
  const auto codec = StringToCodecType(cfg.type);
  if (codec != CODEC_TYPE_H264 && codec != CODEC_TYPE_H265 &&
      codec != CODEC_TYPE_JPEG)
    return {};
  if ((cfg.rc_quality && !ConvertRcQuality(cfg.rc_quality)) ||
      (cfg.rc_mode && !ConvertRcMode(cfg.rc_mode)))
    return {};

  MediaConfig config = {};
  auto &video = config.vid_cfg;
  video.image_cfg.image_info = info;
  video.image_cfg.codec_type = codec;
  video.frame_rate = video.frame_in_rate = cfg.fps ? cfg.fps : 30;
  video.frame_rate_den = video.frame_in_rate_den = 1;
  video.gop_size = cfg.gop;
  video.profile = cfg.profile;
  video.level = cfg.enc_levle;
  video.bit_rate_max = cfg.max_bps;
  if (!cfg.max_bps) {
    int num, den;
    GetPixFmtNumDen(info.pix_fmt, num, den);
    const int64_t pixels = int64_t{info.width} * info.height;
    const int ratio = pixels > 2073600  ? 20
                      : pixels > 921600 ? 17
                      : pixels > 101376 ? 15
                                        : 8;
    const int64_t rate = pixels * video.frame_rate * num / den / ratio;
    if (rate <= 0 || rate > INT_MAX)
      return {};
    video.bit_rate_max = static_cast<int>(rate);
  }
  video.rc_quality = cfg.rc_quality;
  video.rc_mode = cfg.rc_mode;
  return to_param_string(config, cfg.type);
}

namespace {

// The control request can outlive the caller. ParameterBuffer owns its payload
// and frees it with free(), including when the flow rejects the request.
int SendData(const std::shared_ptr<Flow> &flow, uint32_t change,
             const void *data, size_t size, bool terminate = false) {
  if (!flow || (size && !data))
    return -EINVAL;
  auto param = std::make_shared<ParameterBuffer>(0);
  if (size) {
    auto copy = static_cast<uint8_t *>(malloc(size + (terminate ? 1 : 0)));
    if (!copy)
      return -ENOMEM;
    memcpy(copy, data, size);
    if (terminate)
      copy[size] = 0;
    param->SetPtr(copy, size);
  }
  return flow->Control(change, &param);
}

int SendValue(const std::shared_ptr<Flow> &flow, uint32_t change, int value) {
  if (!flow)
    return -EINVAL;
  auto param = std::make_shared<ParameterBuffer>(0);
  param->SetValue(value);
  return flow->Control(change, &param);
}

} // namespace

int video_encoder_set_bps(std::shared_ptr<Flow> &enc_flow, unsigned int target,
                          unsigned int min, unsigned int max) {
  if (target > INT_MAX || min > INT_MAX || max > INT_MAX)
    return -EINVAL;
  const int rates[] = {static_cast<int>(min), static_cast<int>(target),
                       static_cast<int>(max)};
  return SendData(enc_flow, VideoEncoder::kBitRateChange, rates, sizeof(rates));
}

int video_encoder_set_rc_quality(std::shared_ptr<Flow> &enc_flow,
                                 const char *rc_quality) {
  const char *quality = rc_quality ? ConvertRcQuality(rc_quality) : nullptr;
  if (!quality)
    return -EINVAL;
  return SendData(enc_flow, VideoEncoder::kRcQualityChange, quality,
                  strlen(quality), true);
}

int video_encoder_set_rc_mode(std::shared_ptr<Flow> &enc_flow,
                              const char *rc_mode) {
  const char *mode = rc_mode ? ConvertRcMode(rc_mode) : nullptr;
  if (!mode)
    return -EINVAL;
  return SendData(enc_flow, VideoEncoder::kRcModeChange, mode, strlen(mode),
                  true);
}

int video_encoder_set_qp(std::shared_ptr<Flow> &enc_flow, VideoEncoderQp &qps) {
  if (!enc_flow)
    return -EINVAL;

  // qp_max       - 8 ~ 51
  // qp_min       - 0 ~ 48
  if ((qps.qp_max && ((qps.qp_max > 51) || (qps.qp_max < 8))) ||
      (qps.qp_max_i && ((qps.qp_max_i > 51) || (qps.qp_max_i < 8))) ||
      (qps.qp_min < 0) || (qps.qp_min > 48) || (qps.qp_min_i < 0) ||
      (qps.qp_min_i > 48) || (qps.qp_min > qps.qp_max) ||
      (qps.qp_min_i > qps.qp_max_i)) {
    RKMEDIA_LOGE("qp range error. qp_min:[0, 48]; qp_max:[8, 51]\n");
    return -EINVAL;
  }

  if ((qps.qp_init != -1) &&
      ((qps.qp_init > qps.qp_max) || (qps.qp_init < qps.qp_min))) {
    RKMEDIA_LOGE("qp_init should be within [qp_min, qp_max] or equal -1.\n");
    return -EINVAL;
  }

  if (qps.qp_step <= 0 || (qps.qp_step > (qps.qp_max - qps.qp_min))) {
    RKMEDIA_LOGE("qp_step should be within (0, qp_max - qp_min]\n");
    return -EINVAL;
  }

  return SendData(enc_flow, VideoEncoder::kQPChange, &qps, sizeof(qps));
}

int jpeg_encoder_set_qfactor(std::shared_ptr<Flow> &enc_flow, int qfactor) {
  if (qfactor < 1 || qfactor > 99)
    return -EINVAL;
  return SendValue(enc_flow, VideoEncoder::kQPChange, qfactor);
}

int video_encoder_force_idr(std::shared_ptr<Flow> &enc_flow) {
  return SendValue(enc_flow, VideoEncoder::kForceIdrFrame, 0);
}

int video_encoder_set_fps(std::shared_ptr<Flow> &enc_flow, uint8_t out_num,
                          uint8_t out_den, uint8_t in_num, uint8_t in_den) {
  if (!out_num || out_num > 120 || !out_den || out_den > 16 || in_num > 120 ||
      in_den > 16 || (!in_num != !in_den))
    return -EINVAL;
  const uint8_t rates[] = {in_num, in_den, out_num, out_den};
  return SendData(enc_flow, VideoEncoder::kFrameRateChange, rates,
                  sizeof(rates));
}

int video_encoder_set_osd_plt(std::shared_ptr<Flow> &enc_flow,
                              const uint32_t *yuv_plt) {
  return SendData(enc_flow, VideoEncoder::kOSDPltChange, yuv_plt,
                  256 * sizeof(uint32_t));
}

int video_encoder_set_gop_size(std::shared_ptr<Flow> &enc_flow, int gop) {
  if (gop < 0)
    return -EINVAL;
  return SendValue(enc_flow, VideoEncoder::kGopChange, gop);
}

int video_encoder_set_osd_region(std::shared_ptr<Flow> &enc_flow,
                                 OsdRegionData *region_data, int plane_cnt) {
  if (!enc_flow || !region_data || plane_cnt < 0 ||
      region_data->region_id >= OSD_REGIONS_CNT)
    return -EINVAL;

  size_t bytes = 0;
  if (region_data->enable) {
    auto width = region_data->width;
    auto height = region_data->height;
    if (!width || !height || width % 2 || height % 2)
      return -EINVAL;
    // Cover regions carry color in the descriptor and have no bitmap.
    if (region_data->region_type != REGION_TYPE_COVER_EX) {
      const int bytes_per_pixel =
          region_data->region_type == REGION_TYPE_OVERLAY_EX ? 4 : 1;
      if (plane_cnt != bytes_per_pixel || !region_data->buffer ||
          uint64_t{width} * height >
              (INT_MAX - sizeof(OsdRegionData)) / plane_cnt)
        return -EINVAL;
      bytes = static_cast<size_t>(width) * height * plane_cnt;
    }
  }

  auto param = std::make_shared<ParameterBuffer>(0);
  auto copy =
      static_cast<OsdRegionData *>(malloc(sizeof(OsdRegionData) + bytes));
  if (!copy)
    return -ENOMEM;
  memcpy(copy, region_data, sizeof(*copy));
  copy->buffer = nullptr;
  if (bytes) {
    copy->buffer = reinterpret_cast<uint8_t *>(copy + 1);
    memcpy(copy->buffer, region_data->buffer, bytes);
  }
  param->SetPtr(copy, sizeof(*copy) + bytes);
  return enc_flow->Control(VideoEncoder::kOSDDataChange, &param);
}

int video_encoder_set_move_detection(std::shared_ptr<Flow> &enc_flow,
                                     std::shared_ptr<Flow> &md_flow) {
  if (!enc_flow || enc_flow == md_flow)
    return -EINVAL;
  // Preserve the public Flow* payload, including the pointer-sized field on
  // 32-bit builds. The asynchronous consumer can retain the same owner.
  struct Attachment : ParameterBuffer {
    explicit Attachment(const std::shared_ptr<Flow> &flow)
        : ParameterBuffer(0), detector(flow) {}
    std::shared_ptr<Flow> detector;
  };
  std::shared_ptr<ParameterBuffer> param = std::make_shared<Attachment>(md_flow);
  constexpr size_t payload_size = sizeof(Flow *);
  auto data = static_cast<Flow **>(malloc(payload_size));
  if (!data)
    return -ENOMEM;
  *data = md_flow.get();
  param->SetPtr(data, payload_size);
  return enc_flow->Control(VideoEncoder::kMoveDetectionFlow, &param);
}

int video_encoder_set_roi_regions(std::shared_ptr<Flow> &enc_flow,
                                  EncROIRegion *regions, int region_cnt) {
  if (region_cnt < 0 ||
      static_cast<size_t>(region_cnt) > INT_MAX / sizeof(EncROIRegion))
    return -EINVAL;
  return SendData(enc_flow, VideoEncoder::kROICfgChange, regions,
                  sizeof(EncROIRegion) * region_cnt);
}

int video_encoder_set_roi_regions(std::shared_ptr<Flow> &enc_flow,
                                  std::string roi_param) {
  auto regions = StringToRoiRegions(roi_param);
  if (regions.empty() || regions.size() > INT_MAX)
    return -EINVAL;
  return video_encoder_set_roi_regions(enc_flow, regions.data(),
                                       static_cast<int>(regions.size()));
}

int video_move_detect_set_rects(std::shared_ptr<Flow> &md_flow,
                                ImageRect *rects, int rect_cnt) {
  if (!md_flow || !rects || rect_cnt <= 0)
    return -EINVAL;
  return md_flow->Control(easymedia::S_MD_ROI_RECTS, rects, rect_cnt);
}

int video_move_detect_set_rects(std::shared_ptr<Flow> &md_flow,
                                std::string rects_param) {
  if (!md_flow)
    return -EINVAL;
  auto rects = StringToImageRect(rects_param);
  if (rects.empty() ||
      rects.size() > sizeof(MoveDetectEvent::data) / sizeof(MoveDetecInfo))
    return -EINVAL;
  return video_move_detect_set_rects(md_flow, rects.data(),
                                     static_cast<int>(rects.size()));
}

int video_encoder_set_split(std::shared_ptr<Flow> &enc_flow, unsigned int mode,
                            unsigned int size) {
  const uint32_t param[] = {mode, size};
  return SendData(enc_flow, VideoEncoder::kSplitChange, param, sizeof(param));
}

int video_encoder_set_gop_mode(std::shared_ptr<Flow> &enc_flow,
                               EncGopModeParam *mode_params) {
  return SendData(enc_flow, VideoEncoder::kGopModeChange, mode_params,
                  sizeof(*mode_params));
}

int video_encoder_set_avc_profile(std::shared_ptr<Flow> &enc_flow,
                                  int profile_idc, int level) {
  if (profile_idc != 66 && profile_idc != 77 && profile_idc != 100)
    return -EINVAL;
  const int param[] = {profile_idc, level};
  return SendData(enc_flow, VideoEncoder::kProfileChange, param, sizeof(param));
}

int video_encoder_set_userdata(std::shared_ptr<Flow> &enc_flow, void *data,
                               int len, int all_frames) {
  if (!enc_flow || len < 0 || (len && !data))
    return -EINVAL;
  auto param = std::make_shared<ParameterBuffer>(0);
  size_t bytes = static_cast<size_t>(len) + 1;
  auto copy = static_cast<uint8_t *>(malloc(bytes));
  if (!copy)
    return -ENOMEM;
  copy[0] = all_frames ? 1 : 0;
  if (len)
    memcpy(copy + 1, data, len);
  param->SetPtr(copy, bytes);
  return enc_flow->Control(VideoEncoder::kUserDataChange, &param);
}

int video_encoder_set_resolution(std::shared_ptr<Flow> &enc_flow,
                                 VideoResolutionCfg *vid_cfg) {
  return SendData(enc_flow, VideoEncoder::kResolutionChange, vid_cfg,
                  sizeof(*vid_cfg));
}

int video_encoder_set_rotation(std::shared_ptr<Flow> &enc_flow,
                               int rotation_cfg) {
  return SendData(enc_flow, VideoEncoder::kRotationChange, &rotation_cfg,
                  sizeof(rotation_cfg));
}

int video_encoder_enable_statistics(std::shared_ptr<Flow> &enc_flow,
                                    int enable) {
  return SendValue(enc_flow, VideoEncoder::kEnableStatistics, enable);
}

int video_encoder_set_super_frame(std::shared_ptr<Flow> &enc_flow,
                                  VencSuperFrmCfg *super_frm_cfg) {
  return SendData(enc_flow, VideoEncoder::kSuperFrmChange, super_frm_cfg,
                  sizeof(*super_frm_cfg));
}

} // namespace easymedia
