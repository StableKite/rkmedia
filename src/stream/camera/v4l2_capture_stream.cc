// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "v4l2_stream.h"
#include <algorithm>
#include <climits>
#ifdef RKMEDIA_RKRGA_ENABLED
#include "../../rkrga/regions.h"
#endif

namespace easymedia {

class V4L2CaptureStream : public V4L2Stream {
public:
  explicit V4L2CaptureStream(const char *param) : V4L2Stream(param, false) {}
  ~V4L2CaptureStream() override { Close(); }
  static const char *GetStreamName() { return "v4l2_capture_stream"; }
  using V4L2Stream::Read;
  std::shared_ptr<MediaBuffer> Read() override;
  int Open() final;

private:
  std::vector<MediaBuffer> buffers;
};

int V4L2CaptureStream::Open() {
  int ret = V4L2Stream::Open();
  if (ret)
    return ret;
  size_t allocation = 0;
  if (memory_type == V4L2_MEMORY_DMABUF) {
    const auto fmt = pix_fmt == PIX_FMT_NONE ? PIX_FMT_ARGB8888 : pix_fmt;
    int aligned = CalPixFmtSize(fmt, stride, height, 16);
    if (!aligned || size_image > INT_MAX)
      return -EINVAL;
    allocation = std::max<size_t>(aligned, size_image);
  }
  for (unsigned i = 0; i < count; ++i) {
    MediaBuffer memory;
    if (memory_type == V4L2_MEMORY_DMABUF) {
      memory = MediaBuffer::Alloc2(allocation, MediaBuffer::MemType::MEM_HARD_WARE);
      if (memory.GetFD() < 0 || memory.GetSize() < allocation ||
          memory.GetSize() > UINT_MAX)
        return -ENOMEM;
    } else if (!MapBuffer(i, memory)) {
      return -EIO;
    }
    buffers.push_back(memory);
  }
  for (unsigned i = 0; i < count; ++i) {
    v4l2_buffer buf;
    v4l2_plane planes[2] = {};
    InitBuffer(buf, planes, i);
    if (memory_type == V4L2_MEMORY_DMABUF) {
      if (multi) {
        planes[0].m.fd = buffers[i].GetFD();
        planes[0].length = buffers[i].GetSize();
      } else {
        buf.m.fd = buffers[i].GetFD();
        buf.length = buffers[i].GetSize();
      }
    }
    if (v4l2_ctx->Queue(buf))
      return -EIO;
  }
  SetReadable(true);
  return 0;
}

// A value copy of an ImageBuffer shares this lease. Only the final view
// returns the slot to an active stream. Metadata plane pointers must never
// refer to the stack used by DQBUF.
class CaptureLease {
public:
  CaptureLease(const std::shared_ptr<V4L2Context> &context,
               const v4l2_buffer &buffer, const v4l2_plane *planes)
      : ctx(context), buf(buffer) {
    if (planes) {
      std::copy_n(planes, 2, saved);
      buf.m.planes = saved;
    }
  }
  ~CaptureLease() {
    int status = ctx->Queue(buf);
    if (status && status != -ECANCELED)
      RKMEDIA_LOGE("V4L2: failed to return slot %u\n", buf.index);
  }

private:
  std::shared_ptr<V4L2Context> ctx;
  v4l2_buffer buf;
  v4l2_plane saved[2];
};

std::shared_ptr<MediaBuffer> V4L2CaptureStream::Read() {
  if (!v4l2_ctx || !v4l2_ctx->Start())
    return nullptr;
  v4l2_buffer buf;
  v4l2_plane planes[2] = {};
  InitBuffer(buf, planes);
  if (v4l2_ctx->Dequeue(buf) < 0 || buf.index >= buffers.size())
    return nullptr;
  if (multi && buf.length != plane_cnt) {
    v4l2_ctx->Stop();
    return nullptr;
  }
  auto lease = std::make_shared<CaptureLease>(v4l2_ctx, buf,
                                               multi ? planes : nullptr);
  auto &memory = buffers[buf.index];
  const size_t bytes = multi ? planes[0].bytesused : buf.bytesused;
  if ((buf.flags & V4L2_BUF_FLAG_ERROR) || !bytes || bytes < payload ||
      bytes > memory.GetSize() || (multi && planes[0].data_offset))
    return nullptr;
  if (plane_cnt == 2 && (planes[1].bytesused > memory.GetDbgInfoSize() ||
                         planes[1].data_offset > planes[1].bytesused))
    return nullptr;
  if (memory_type == V4L2_MEMORY_DMABUF &&
      (multi ? planes[0].m.fd : buf.m.fd) != memory.GetFD())
    return nullptr;

  std::shared_ptr<MediaBuffer> picture;
#ifdef RKMEDIA_RKRGA_ENABLED
  std::vector<ImageBorder> borders;
  std::map<int, Overlay> overlays;
#endif
  {
    AutoLockMutex lock(param_mtx);
    if (enable_user_picture)
      picture = user_picture;
#ifdef RKMEDIA_RKRGA_ENABLED
    if (!picture && pix_fmt != PIX_FMT_NONE) {
      borders = lines;
      overlays = osds;
    }
#endif
  }
  std::shared_ptr<MediaBuffer> result;
  if (picture) {
    ImageInfo info = {pix_fmt, width, height, width, height};
    result = std::make_shared<ImageBuffer>(*picture, info);
  } else {
    if (pix_fmt == PIX_FMT_NONE) {
      result = std::make_shared<MediaBuffer>(memory);
      result->SetType(Type::Video);
    } else {
      ImageInfo info = {pix_fmt, width, height, stride, height};
      auto image = std::make_shared<ImageBuffer>(memory, info);
#ifdef RKMEDIA_RKRGA_ENABLED
      if (!borders.empty() || !overlays.empty()) {
        std::map<int, OsdInfo> regions;
        for (const auto &entry : overlays)
          regions.emplace(entry.first, entry.second.info);
        if (DrawRegions(image, borders, regions, nullptr))
          return nullptr;
      }
#endif
      result = image;
    }
    result->SetRelatedSPtr(lease);
    result->SetValidSize(bytes);
    if (plane_cnt == 2) {
      result->SetDbgInfo(static_cast<uint8_t *>(memory.GetDbgInfo()) +
                         planes[1].data_offset);
      result->SetDbgInfoSize(planes[1].bytesused - planes[1].data_offset);
    }
  }
  result->SetAtomicTimeVal(buf.timestamp);
  result->SetTimeVal(buf.timestamp);
  return result;
}

DEFINE_STREAM_FACTORY(V4L2CaptureStream, Stream)

const char *FACTORY(V4L2CaptureStream)::ExpectedInputDataType() {
  return nullptr;
}

const char *FACTORY(V4L2CaptureStream)::OutPutDataType() {
  return GetStringOfV4L2Fmts().c_str();
}

} // namespace easymedia
