// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#define IN_EASYMEDIA_STREAM_CC
#include "stream.h"

#include <errno.h>

#include "utils.h"

namespace easymedia {

static size_t local_read(void *ptr, size_t size, size_t nmemb, void *stream) {
  if (!size || !nmemb)
    return 0;
  if (!stream || !ptr) {
    errno = EINVAL;
    return SIZE_MAX;
  }
  Stream *s = static_cast<Stream *>(stream);
  return s->Read(ptr, size, nmemb);
}

static size_t local_write(const void *ptr, size_t size, size_t nmemb,
                          void *stream) {
  if (!size || !nmemb)
    return 0;
  if (!stream || !ptr) {
    errno = EINVAL;
    return SIZE_MAX;
  }
  Stream *s = static_cast<Stream *>(stream);
  return s->Write(ptr, size, nmemb);
}

static int local_seek(void *stream, int64_t offset, int whence) {
  if (!stream) {
    errno = EINVAL;
    return -1;
  }
  Stream *s = static_cast<Stream *>(stream);
  return s->Seek(offset, whence);
}

static long local_tell(void *stream) {
  if (!stream) {
    errno = EINVAL;
    return -1;
  }
  Stream *s = static_cast<Stream *>(stream);
  return s->Tell();
}

int local_close(void *stream) {
  if (!stream) {
    errno = EINVAL;
    return -1;
  }
  Stream *s = static_cast<Stream *>(stream);
  return s->Close();
}

StreamOperation Stream::c_operations = {local_close, local_read, local_write,
                                        local_seek, local_tell};

int Stream::Close() {
  readable = false;
  writeable = false;
  seekable = false;
  return 0;
}

DEFINE_REFLECTOR(Stream)

// request should equal stream_name
DEFINE_FACTORY_COMMON_PARSE(Stream)

DEFINE_PART_FINAL_EXPOSE_PRODUCT(Stream, Stream)

bool Stream::ReadImage(void *ptr, const ImageInfo &info) {
  const int bytes = CalPixFmtSize(info.pix_fmt, info.width, info.height);
  if (!ptr || !bytes || info.vir_width < info.width ||
      info.vir_height < info.height || !CalPixFmtSize(info))
    return false;

  const auto fmt = info.pix_fmt;
  const bool yuv420 =
      fmt == PIX_FMT_YUV420P || fmt == PIX_FMT_NV12 || fmt == PIX_FMT_NV21;
  const bool yuv422 =
      fmt == PIX_FMT_YUV422P || fmt == PIX_FMT_NV16 || fmt == PIX_FMT_NV61;
  if ((yuv420 || yuv422 || fmt == PIX_FMT_YUYV422 || fmt == PIX_FMT_UYVY422) &&
      ((info.width | info.vir_width) & 1))
    return false;
  if (yuv420 && ((info.height | info.vir_height) & 1))
    return false;

  if (fmt == PIX_FMT_FBC0 || fmt == PIX_FMT_FBC2 ||
      (info.width == info.vir_width && info.height == info.vir_height))
    return Read(ptr, 1, bytes) == static_cast<size_t>(bytes);

  const auto read_plane = [this](uint8_t *dst, size_t width, size_t stride,
                                 int rows) {
    if (width == stride)
      return Read(dst, 1, width * rows) == width * rows;
    for (int i = 0; i < rows; ++i) {
      if (Read(dst + i * stride, 1, width) != width)
        return false;
    }
    return true;
  };

  auto data = static_cast<uint8_t *>(ptr);
  if (!yuv420 && !yuv422) {
    int num, den;
    GetPixFmtNumDen(fmt, num, den);
    return read_plane(data, info.width * num, info.vir_width * num,
                      info.height);
  }

  if (!read_plane(data, info.width, info.vir_width, info.height))
    return false;
  auto chroma = data + info.vir_width * info.vir_height;
  const int vertical = yuv420 ? 2 : 1;
  const int rows = info.height / vertical;
  if (fmt != PIX_FMT_YUV420P && fmt != PIX_FMT_YUV422P)
    return read_plane(chroma, info.width, info.vir_width, rows);
  const int stride = info.vir_width / 2;
  const int width = info.width / 2;
  return read_plane(chroma, width, stride, rows) &&
         read_plane(chroma + stride * (info.vir_height / vertical), width,
                    stride, rows);
}

} // namespace easymedia
