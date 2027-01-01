// Copyright 2021 Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "v4l2_stream.h"
#include <climits>

namespace easymedia {

class V4L2OutputStream : public V4L2Stream {
public:
  explicit V4L2OutputStream(const char *param) : V4L2Stream(param, true) {}
  ~V4L2OutputStream() override { Close(); }
  static const char *GetStreamName() { return "v4l2_output_stream"; }
  using V4L2Stream::Write;
  bool Write(std::shared_ptr<MediaBuffer>) override;
  int Open() final;

private:
  std::mutex write_mutex;
  MediaBuffer mapped;
  std::shared_ptr<MediaBuffer> pending;
};

int V4L2OutputStream::Open() {
  int ret = V4L2Stream::Open();
  if (ret)
    return ret;
  // Write is synchronous. Only one slot is outstanding.
  if (memory_type == V4L2_MEMORY_MMAP && !MapBuffer(0, mapped))
    return -EIO;
  SetWriteable(true);
  return 0;
}

bool V4L2OutputStream::Write(std::shared_ptr<MediaBuffer> input) {
  std::lock_guard<std::mutex> guard(write_mutex);
  if (!input || !input->IsValid() || input->GetValidSize() > input->GetSize() ||
      input->GetSize() > UINT_MAX || !v4l2_ctx || v4l2_ctx->Stopped())
    return false;
  const size_t size = input->GetValidSize();
  if (payload && size < payload)
    return false;
  if (input->GetType() == Type::Image) {
    const auto &image = static_cast<const ImageBuffer &>(*input);
    if (image.GetPixelFormat() != pix_fmt || image.GetWidth() != width ||
        image.GetHeight() != height || image.GetVirWidth() != stride ||
        image.GetVirHeight() != height)
      return false;
  }
  v4l2_buffer buf;
  v4l2_plane planes[2] = {};
  InitBuffer(buf, planes);
  buf.timestamp = input->GetTimeVal();
  if (memory_type == V4L2_MEMORY_DMABUF) {
    if (input->GetFD() < 0 || input->GetSize() < size_image)
      return false;
    if (multi) {
      planes[0].m.fd = input->GetFD();
      planes[0].length = input->GetSize();
    } else {
      buf.m.fd = input->GetFD();
      buf.length = input->GetSize();
    }
  } else {
    if (!input->GetPtr() || size > mapped.GetSize())
      return false;
    input->BeginCPUAccess(true);
    memcpy(mapped.GetPtr(), input->GetPtr(), size);
    input->EndCPUAccess(true);
    if (multi)
      planes[0].length = mapped.GetSize();
    else
      buf.length = mapped.GetSize();
  }
  if (multi)
    planes[0].bytesused = size;
  else
    buf.bytesused = size;
  if (v4l2_ctx->Queue(buf))
    return false;
  pending = input;
  if (!v4l2_ctx->Start() || v4l2_ctx->Dequeue(buf) < 0) {
    v4l2_ctx->Stop();
    return false;
  }
  pending.reset();
  return buf.index == 0 && !(buf.flags & V4L2_BUF_FLAG_ERROR);
}

DEFINE_STREAM_FACTORY(V4L2OutputStream, Stream)

const char *FACTORY(V4L2OutputStream)::ExpectedInputDataType() {
  return GetStringOfV4L2Fmts().c_str();
}

const char *FACTORY(V4L2OutputStream)::OutPutDataType() { return nullptr; }

} // namespace easymedia
