// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "image.h"

#include <cerrno>
#include <cstdlib>
#include <limits.h>
#include <stdint.h>
#include <string.h>

#include "key_string.h"
#include "media_type.h"
#include "parse_number.h"
#include "utils.h"

void GetPixFmtNumDen(const PixelFormat &fmt, int &num, int &den) {
  num = 0;
  den = 1;
  switch (fmt) {
  case PIX_FMT_RGB332:
    num = 1;
    break;
  case PIX_FMT_YUV420P:
  case PIX_FMT_NV12:
  case PIX_FMT_NV21:
  case PIX_FMT_FBC0:
    num = 3;
    den = 2;
    break;
  case PIX_FMT_YUV422P:
  case PIX_FMT_NV16:
  case PIX_FMT_NV61:
  case PIX_FMT_YUYV422:
  case PIX_FMT_UYVY422:
  case PIX_FMT_RGB565:
  case PIX_FMT_BGR565:
  case PIX_FMT_FBC2:
    num = 2;
    break;
  case PIX_FMT_RGB888:
  case PIX_FMT_BGR888:
    num = 3;
    break;
  case PIX_FMT_ARGB8888:
  case PIX_FMT_ABGR8888:
    num = 4;
    break;
  default:
    RKMEDIA_LOGI("unsupport get num/den for pixel fmt: %d\n", fmt);
  }
}

int CalPixFmtSize(const PixelFormat &fmt, const int width, const int height,
                  int align) {
  if (width <= 0 || height <= 0)
    return 0;
  int num, den;
  GetPixFmtNumDen(fmt, num, den);
  if (!num)
    return 0;

  const bool fbc = fmt == PIX_FMT_FBC0 || fmt == PIX_FMT_FBC2;
  if (fbc)
    align = 16;
  uint64_t w = width;
  uint64_t h = height;
  if (align > 1) {
    w = (w + align - 1) / align * align;
    h = (h + align - 1) / align * align;
  }
  // All supported formats take at least one byte per pixel. Bound the
  // product before multiplying by bytes per pixel, even on 32-bit targets.
  const uint64_t pixels = w * h;
  if (pixels > INT_MAX)
    return 0;
  const uint64_t header = fbc ? (pixels / 16 + 4095) / 4096 * 4096 : 0;
  const uint64_t size = header + (pixels * num + den - 1) / den;
  return size <= INT_MAX ? static_cast<int>(size) : 0;
}

static const struct PixFmtStringEntry {
  PixelFormat fmt;
  const char *type_str;
} pix_fmt_string_map[] = {
    {PIX_FMT_YUV420P, IMAGE_YUV420P},   {PIX_FMT_NV12, IMAGE_NV12},
    {PIX_FMT_NV21, IMAGE_NV21},         {PIX_FMT_YUV422P, IMAGE_YUV422P},
    {PIX_FMT_NV16, IMAGE_NV16},         {PIX_FMT_NV61, IMAGE_NV61},
    {PIX_FMT_YUYV422, IMAGE_YUYV422},   {PIX_FMT_UYVY422, IMAGE_UYVY422},
    {PIX_FMT_RGB332, IMAGE_RGB332},     {PIX_FMT_RGB565, IMAGE_RGB565},
    {PIX_FMT_BGR565, IMAGE_BGR565},     {PIX_FMT_RGB888, IMAGE_RGB888},
    {PIX_FMT_BGR888, IMAGE_BGR888},     {PIX_FMT_ARGB8888, IMAGE_ARGB8888},
    {PIX_FMT_ABGR8888, IMAGE_ABGR8888}, {PIX_FMT_FBC0, IMAGE_FBC0},
    {PIX_FMT_FBC2, IMAGE_FBC2}};

PixelFormat StringToPixFmt(const char *type) {
  if (!type)
    return PIX_FMT_NONE;
  FIND_ENTRY_TARGET_BY_STRCMP(type, pix_fmt_string_map, type_str, fmt)
  return PIX_FMT_NONE;
}

const char *PixFmtToString(PixelFormat fmt) {
  FIND_ENTRY_TARGET(fmt, pix_fmt_string_map, fmt, type_str)
  return nullptr;
}

namespace easymedia {
bool ParseImageInfoFromMap(std::map<std::string, std::string> &values,
                           ImageInfo &info, bool input) {
  const ParameterView params(values);
  ImageInfo parsed = {};
  const char *type = input ? KEY_INPUTDATATYPE : KEY_OUTPUTDATATYPE;
  parsed.pix_fmt = StringToPixFmt(params[type].c_str());
  if (parsed.pix_fmt == PIX_FMT_NONE ||
      !ParseInt(params[KEY_BUFFER_WIDTH], parsed.width) ||
      !ParseInt(params[KEY_BUFFER_HEIGHT], parsed.height) ||
      !ParseInt(params[KEY_BUFFER_VIR_WIDTH], parsed.vir_width) ||
      !ParseInt(params[KEY_BUFFER_VIR_HEIGHT], parsed.vir_height) ||
      parsed.width <= 0 || parsed.height <= 0 ||
      parsed.vir_width < parsed.width || parsed.vir_height < parsed.height ||
      !CalPixFmtSize(parsed))
    return false;
  info = parsed;
  return true;
}

std::string to_param_string(const ImageInfo &info, bool input) {
  std::string s;
  const char *fmt = PixFmtToString(info.pix_fmt);
  if (!fmt)
    return s;
  if (input)
    PARAM_STRING_APPEND(s, KEY_INPUTDATATYPE, fmt);
  else
    PARAM_STRING_APPEND(s, KEY_OUTPUTDATATYPE, fmt);
  PARAM_STRING_APPEND_TO(s, KEY_BUFFER_WIDTH, info.width);
  PARAM_STRING_APPEND_TO(s, KEY_BUFFER_HEIGHT, info.height);
  PARAM_STRING_APPEND_TO(s, KEY_BUFFER_VIR_WIDTH, info.vir_width);
  PARAM_STRING_APPEND_TO(s, KEY_BUFFER_VIR_HEIGHT, info.vir_height);
  return s;
}

std::string TwoImageRectToString(const std::vector<ImageRect> &src_dst) {
  if (src_dst.size() < 2)
    return {};
  char r[128] = {0};
  snprintf(r, sizeof(r), "(%d,%d,%d,%d)%s(%d,%d,%d,%d)", src_dst[0].x,
           src_dst[0].y, src_dst[0].w, src_dst[0].h, KEY_RIGHT_DIRECTION,
           src_dst[1].x, src_dst[1].y, src_dst[1].w, src_dst[1].h);
  return r;
}

static bool ParseRect(const char *&cursor, ImageRect &rect) {
  if (*cursor != '(')
    return false;
  ++cursor;
  int *fields[] = {&rect.x, &rect.y, &rect.w, &rect.h};
  for (size_t i = 0; i < 4; ++i) {
    char *end;
    errno = 0;
    const auto value = std::strtol(cursor, &end, 10);
    if (errno || value < INT_MIN || value > INT_MAX || end == cursor)
      return false;
    end += strspn(end, " \t");
    if (*end != (i == 3 ? ')' : ','))
      return false;
    *fields[i] = static_cast<int>(value);
    cursor = end + 1;
  }
  cursor += strspn(cursor, " \t\r\n");
  return true;
}

std::vector<ImageRect> StringToTwoImageRect(const std::string &text) {
  const char *cursor = text.c_str();
  ImageRect src, dst;
  constexpr size_t arrow = sizeof(KEY_RIGHT_DIRECTION) - 1;
  if (!ParseRect(cursor, src) || strncmp(cursor, KEY_RIGHT_DIRECTION, arrow))
    return {};
  cursor += arrow;
  cursor += strspn(cursor, " \t");
  if (!ParseRect(cursor, dst) || cursor != text.c_str() + text.size())
    return {};
  return {src, dst};
}

std::string ImageRectToString(const ImageRect &rect) {
  char r[64];
  snprintf(r, sizeof(r), "(%d,%d,%d,%d)", rect.x, rect.y, rect.w, rect.h);
  return r;
}

std::vector<ImageRect> StringToImageRect(const std::string &text) {
  std::vector<ImageRect> result;
  const char *cursor = text.c_str();
  while (cursor < text.c_str() + text.size()) {
    ImageRect rect;
    if (!ParseRect(cursor, rect))
      return {};
    result.push_back(rect);
    if (*cursor == ',' || *cursor == ';') {
      ++cursor;
      cursor += strspn(cursor, " \t");
    } else if (!strncmp(cursor, KEY_RIGHT_DIRECTION,
                        sizeof(KEY_RIGHT_DIRECTION) - 1)) {
      cursor += sizeof(KEY_RIGHT_DIRECTION) - 1;
      cursor += strspn(cursor, " \t");
    }
  }
  return result;
}

} // namespace easymedia
