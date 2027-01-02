// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "sound.h"

#include <string.h>

#include "key_string.h"
#include "media_type.h"
#include "parse_number.h"
#include "utils.h"

static const struct SampleFormatEntry {
  SampleFormat fmt;
  const char *fmt_str;
} sample_format_string_map[] = {
    {SAMPLE_FMT_U8, AUDIO_PCM_U8},     {SAMPLE_FMT_S16, AUDIO_PCM_S16},
    {SAMPLE_FMT_S32, AUDIO_PCM_S32},   {SAMPLE_FMT_FLT, AUDIO_PCM_FLT},
    {SAMPLE_FMT_U8P, AUDIO_PCM_U8P},   {SAMPLE_FMT_S16P, AUDIO_PCM_S16P},
    {SAMPLE_FMT_S32P, AUDIO_PCM_S32P}, {SAMPLE_FMT_FLTP, AUDIO_PCM_FLTP},
    {SAMPLE_FMT_G711A, AUDIO_G711A},   {SAMPLE_FMT_G711U, AUDIO_G711U},
    {SAMPLE_FMT_FLTP, AUDIO_AAC},     {SAMPLE_FMT_G711U, "audio:g711u"},
};

const char *SampleFmtToString(SampleFormat fmt) {
  FIND_ENTRY_TARGET(fmt, sample_format_string_map, fmt, fmt_str)
  return nullptr;
}

SampleFormat StringToSampleFmt(const char *fmt_str) {
  if (!fmt_str)
    return SAMPLE_FMT_NONE;
  FIND_ENTRY_TARGET_BY_STRCMP(fmt_str, sample_format_string_map, fmt_str, fmt)
  return SAMPLE_FMT_NONE;
}

bool SampleInfoIsValid(const SampleInfo &sample_info) {
  return sample_info.sample_rate > 0 && sample_info.nb_samples >= 0 &&
         GetSampleSize(sample_info) != 0;
}

size_t GetSampleSize(const SampleInfo &sample_info) {
  if (sample_info.channels <= 0)
    return 0;
  size_t sample_size = sample_info.channels;
  switch (sample_info.fmt) {
  case SAMPLE_FMT_U8:
  case SAMPLE_FMT_U8P:
  case SAMPLE_FMT_G711A:
  case SAMPLE_FMT_G711U:
    return sample_size;
  case SAMPLE_FMT_S16:
  case SAMPLE_FMT_S16P:
    return sample_size <= SIZE_MAX / 2 ? sample_size * 2 : 0;
  case SAMPLE_FMT_S32:
  case SAMPLE_FMT_S32P:
  case SAMPLE_FMT_FLT:
  case SAMPLE_FMT_FLTP:
    return sample_size <= SIZE_MAX / 4 ? sample_size * 4 : 0;
  default:
    return 0;
  }
}

namespace easymedia {

bool ParseSampleInfoFromMap(std::map<std::string, std::string> &values,
                            SampleInfo &si) {
  const ParameterView params(values);
  std::string value;
  CHECK_EMPTY(value, params, KEY_INPUTDATATYPE)
  SampleInfo info = {};
  info.fmt = StringToSampleFmt(value.c_str());
  if (info.fmt == SAMPLE_FMT_NONE) {
    RKMEDIA_LOGI("unsupport sample fmt %s\n", value.c_str());
    return false;
  }
  CHECK_EMPTY(value, params, KEY_CHANNELS)
  if (!ParseInt(value, info.channels))
    return false;
  CHECK_EMPTY(value, params, KEY_SAMPLE_RATE)
  if (!ParseInt(value, info.sample_rate))
    return false;
  CHECK_EMPTY(value, params, KEY_FRAMES)
  if (!ParseInt(value, info.nb_samples) || !SampleInfoIsValid(info))
    return false;
  si = info;
  return true;
}

std::string to_param_string(const SampleInfo &si) {
  std::string s;
  const char *fmt = SampleFmtToString(si.fmt);
  if (!fmt)
    return s;
  PARAM_STRING_APPEND(s, KEY_INPUTDATATYPE, fmt);
  PARAM_STRING_APPEND_TO(s, KEY_CHANNELS, si.channels);
  PARAM_STRING_APPEND_TO(s, KEY_SAMPLE_RATE, si.sample_rate);
  PARAM_STRING_APPEND_TO(s, KEY_FRAMES, si.nb_samples);
  return s;
}

} // namespace easymedia
