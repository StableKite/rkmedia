// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "v4l2_stream.h"

#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include "../../parse_number.h"
#ifdef RKMEDIA_RKRGA_ENABLED
#include "../../rkrga/regions.h"
#endif

#include "control.h"

namespace easymedia {

V4L2Context::V4L2Context(enum v4l2_buf_type cap_type, v4l2_io io_func,
                         const std::string &device)
    : fd(-1), capture_type(cap_type), vio(io_func), started(false) {
  fd = v4l2_open(device.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK, 0);
  if (fd < 0)
    RKMEDIA_LOGE("V4L2-CTX: open %s failed %m\n", device.c_str());
}

V4L2Context::~V4L2Context() {
  if (fd >= 0) {
    Stop();
    v4l2_close(fd);
  }
}

bool V4L2Context::Start() {
  std::lock_guard<std::mutex> guard(mtx);
  if (stopped)
    return false;
  if (!started)
    started = IoCtrl(VIDIOC_STREAMON, &capture_type) == 0;
  return started;
}

bool V4L2Context::Stop() {
  // Retirement is final, even if the source thread hasn't started reading.
  std::lock_guard<std::mutex> guard(mtx);
  stopped = true;
  if (started && IoCtrl(VIDIOC_STREAMOFF, &capture_type) < 0)
    return false;
  started = false;
  return true;
}

int V4L2Context::Queue(v4l2_buffer &buffer) {
  std::lock_guard<std::mutex> guard(mtx);
  if (stopped)
    return -ECANCELED;
  return IoCtrl(VIDIOC_QBUF, &buffer);
}

int V4L2Context::Dequeue(v4l2_buffer &buffer) {
  const short events = V4L2_TYPE_IS_OUTPUT(capture_type) ? POLLOUT : POLLIN;
  while (!stopped) {
    int ret = IoCtrl(VIDIOC_DQBUF, &buffer);
    if (ret >= 0 || errno != EAGAIN)
      return ret;
    pollfd pfd = {fd, events, 0};
    // A broken or disconnected driver may never signal the descriptor
    // after STREAMOFF. Periodically check the stop condition as well.
    ret = poll(&pfd, 1, 100);
    if (ret < 0 && errno != EINTR)
      return -errno;
    if (ret > 0 && !(pfd.revents & events))
      return -EIO;
  }
  return -ECANCELED;
}

int V4L2Context::IoCtrl(unsigned long int request, void *arg) {
  if (fd < 0) {
    errno = EINVAL;
    return -1;
  }
  return V4L2IoCtl(&vio, fd, request, arg);
}

V4L2MediaCtl::V4L2MediaCtl() = default;
V4L2MediaCtl::~V4L2MediaCtl() = default;

V4L2Stream::V4L2Stream(const char *param, bool writing)
    : output(writing),
      buffer_type(writing ? V4L2_BUF_TYPE_VIDEO_OUTPUT
                          : V4L2_BUF_TYPE_VIDEO_CAPTURE),
      memory_type(writing ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP),
      quantization(writing ? V4L2_QUANTIZATION_FULL_RANGE
                           : V4L2_QUANTIZATION_LIM_RANGE) {
  std::map<std::string, std::string> params;
  if (!param || !parse_media_param_map(param, params))
    return;
  device = params[KEY_DEVICE];
  sub_device = params[KEY_SUB_DEVICE];
  auto optional = [&](const char *key, int &value) {
    return !params.count(key) || ParseInt(params.at(key), value);
  };
  int frames = 2, lib = 0;
  if (device.empty() || !ParseInt(params[KEY_BUFFER_WIDTH], width) ||
      !ParseInt(params[KEY_BUFFER_HEIGHT], height) || width <= 0 || height <= 0 ||
      !optional(KEY_CAMERA_ID, camera_id) || camera_id < 0 ||
      !optional(KEY_USE_LIBV4L2, lib) || (lib != 0 && lib != 1) ||
      !optional(KEY_FRAMES, frames) || frames < 2 ||
      !optional(KEY_V4L2_QUANTIZATION, quantization) ||
      quantization < 0 || quantization > V4L2_QUANTIZATION_LIM_RANGE)
    return;
  count = frames;
  use_libv4l2 = lib != 0;
  if (!optional(KEY_V4L2_COLORSPACE, colorspace)) {
    const auto &cs = params[KEY_V4L2_COLORSPACE];
    colorspace = GetV4L2ColorSpaceByString(cs.c_str());
    if (!colorspace && cs != KEY_V4L2_CS(DEFAULT))
      return;
  }
  if (colorspace < 0 || colorspace > V4L2_COLORSPACE_DCI_P3)
    return;
  const auto &type = params[KEY_V4L2_CAP_TYPE];
  if (!type.empty()) {
    if (type == (writing ? KEY_V4L2_C_TYPE(VIDEO_OUTPUT_MPLANE)
                         : KEY_V4L2_C_TYPE(VIDEO_CAPTURE_MPLANE)))
      multi = true;
    else if (type != (writing ? KEY_V4L2_C_TYPE(VIDEO_OUTPUT)
                              : KEY_V4L2_C_TYPE(VIDEO_CAPTURE)))
      return;
  }
  const auto &memory = params[KEY_V4L2_MEM_TYPE];
  if (!memory.empty()) {
    if (memory == KEY_V4L2_M_TYPE(MEMORY_MMAP))
      memory_type = V4L2_MEMORY_MMAP;
    else if (memory == KEY_V4L2_M_TYPE(MEMORY_DMABUF))
      memory_type = V4L2_MEMORY_DMABUF;
    else
      return;
  }
  auto &format = params[writing ? KEY_INPUTDATATYPE : KEY_OUTPUTDATATYPE];
  if (format.empty())
    format = IMAGE_NV12;
  fourcc = GetV4L2FmtByString(format.c_str());
  pix_fmt = StringToPixFmt(format.c_str());
  configured = fourcc && (pix_fmt == PIX_FMT_NONE ||
                          CalPixFmtSize(pix_fmt, width, height));
}

int V4L2Stream::Open() {
  if (!configured || !SetV4L2IoFunction(&vio, use_libv4l2))
    return -EINVAL;
  devname = device;
  if (device == MB_ENTITY_NAME || device == S0_ENTITY_NAME ||
      device == S1_ENTITY_NAME || device == S2_ENTITY_NAME) {
#ifdef RKAIQ
    v4l2_medctl = std::make_shared<V4L2MediaCtl>();
    devname = v4l2_medctl->media_ctl_infos.GetVideoNode(camera_id, device.c_str());
    if (devname.empty())
      return -ENODEV;
#else
    return -EINVAL;
#endif
  }
  v4l2_ctx = std::make_shared<V4L2Context>(buffer_type, vio, devname);
  fd = v4l2_ctx->GetDeviceFd();
  if (fd < 0)
    return -ENODEV;

  v4l2_capability cap = {};
  if (v4l2_ctx->IoCtrl(VIDIOC_QUERYCAP, &cap) < 0)
    return -EIO;
  const auto caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                        ? cap.device_caps : cap.capabilities;
  const auto single = output ? V4L2_CAP_VIDEO_OUTPUT : V4L2_CAP_VIDEO_CAPTURE;
  const auto planar = output ? V4L2_CAP_VIDEO_OUTPUT_MPLANE
                             : V4L2_CAP_VIDEO_CAPTURE_MPLANE;
  if (!(caps & V4L2_CAP_STREAMING) || !(caps & (single | planar)))
    return -ENOTSUP;
  multi = (caps & planar) && (multi || !(caps & single));
  if (multi)
    buffer_type = output ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                         : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  v4l2_ctx->SetCapType(buffer_type);
  v4l2_format fmt = {};
  fmt.type = buffer_type;
  if (multi) {
    auto &pix = fmt.fmt.pix_mp;
    pix.width = width;
    pix.height = height;
    pix.pixelformat = fourcc;
    pix.field = V4L2_FIELD_INTERLACED;
    pix.colorspace = colorspace;
    pix.quantization = quantization;
  } else {
    auto &pix = fmt.fmt.pix;
    pix.width = width;
    pix.height = height;
    pix.pixelformat = fourcc;
    pix.field = V4L2_FIELD_INTERLACED;
    pix.colorspace = colorspace;
    if (caps & V4L2_CAP_EXT_PIX_FORMAT)
      pix.priv = V4L2_PIX_FMT_PRIV_MAGIC;
    pix.quantization = quantization;
  }
  if (v4l2_ctx->IoCtrl(VIDIOC_S_FMT, &fmt) < 0)
    return -EIO;
  const auto &mp = fmt.fmt.pix_mp;
  const auto &sp = fmt.fmt.pix;
  if ((multi ? mp.pixelformat : sp.pixelformat) != fourcc ||
      (multi ? mp.width : sp.width) != static_cast<unsigned>(width) ||
      (multi ? mp.height : sp.height) != static_cast<unsigned>(height))
    return -EINVAL;
  plane_cnt = multi ? mp.num_planes : 1;
  // Rockchip can append a statistics plane to the contiguous image.
  if (!plane_cnt || plane_cnt > 2 ||
      (plane_cnt > 1 && (output || memory_type != V4L2_MEMORY_MMAP)))
    return -ENOTSUP;
  size_image = multi ? mp.plane_fmt[0].sizeimage : sp.sizeimage;
  const unsigned bytes = multi ? mp.plane_fmt[0].bytesperline : sp.bytesperline;
  stride = width;
  if (pix_fmt != PIX_FMT_NONE) {
    if (bytes && pix_fmt != PIX_FMT_FBC0 && pix_fmt != PIX_FMT_FBC2) {
      // For contiguous planar YUV, bytesperline is the Y stride.
      unsigned step = 1;
      switch (pix_fmt) {
      case PIX_FMT_YUYV422:
      case PIX_FMT_UYVY422:
      case PIX_FMT_RGB565:
      case PIX_FMT_BGR565:
        step = 2;
        break;
      case PIX_FMT_RGB888:
      case PIX_FMT_BGR888:
        step = 3;
        break;
      case PIX_FMT_ARGB8888:
      case PIX_FMT_ABGR8888:
        step = 4;
        break;
      default:
        break;
      }
      if (bytes % step || bytes / step > INT_MAX ||
          bytes / step < static_cast<unsigned>(width))
        return -EINVAL;
      stride = bytes / step;
    }
    payload = CalPixFmtSize(pix_fmt, stride, height);
    if (!payload || (size_image && payload > size_image))
      return -EINVAL;
  }
  v4l2_requestbuffers req = {};
  req.type = buffer_type;
  req.count = count;
  req.memory = memory_type;
  if (v4l2_ctx->IoCtrl(VIDIOC_REQBUFS, &req) < 0 || !req.count)
    return -EIO;
  count = req.count;
  return 0;
}

void V4L2Stream::InitBuffer(v4l2_buffer &buf, v4l2_plane *planes,
                            unsigned index) const {
  buf = {};
  buf.type = buffer_type;
  buf.memory = memory_type;
  buf.index = index;
  if (multi) {
    buf.m.planes = planes;
    buf.length = plane_cnt;
  }
}

namespace {
struct Mapping {
  explicit Mapping(v4l2_io io) : vio(io) {}
  ~Mapping() {
    for (unsigned i = 0; i < 2; ++i)
      if (ptr[i] != MAP_FAILED)
        vio.munmap_f(ptr[i], length[i]);
    if (dmafd >= 0)
      close(dmafd);
  }
  v4l2_io vio;
  void *ptr[2] = {MAP_FAILED, MAP_FAILED};
  size_t length[2] = {};
  int dmafd = -1;
};

#ifdef RKMEDIA_RKRGA_ENABLED
template <typename Region>
bool FitsFrame(const Region &r, int width, int height) {
  return r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 &&
         r.x <= width - r.w && r.y <= height - r.h;
}
#endif
} // namespace

bool V4L2Stream::MapBuffer(unsigned index, MediaBuffer &buffer) {
  v4l2_buffer buf;
  v4l2_plane planes[2] = {};
  InitBuffer(buf, planes, index);
  if (v4l2_ctx->IoCtrl(VIDIOC_QUERYBUF, &buf) < 0 ||
      (multi && buf.length != plane_cnt))
    return false;
  auto mapping = std::make_shared<Mapping>(vio);
  for (unsigned i = 0; i < plane_cnt; ++i) {
    const size_t length = multi ? planes[i].length : buf.length;
    const auto offset = multi ? planes[i].m.mem_offset : buf.m.offset;
    if (!length || (!i && (length < payload || length < size_image)))
      return false;
    mapping->length[i] = length;
    mapping->ptr[i] = v4l2_mmap(nullptr, length, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, fd, offset);
    if (mapping->ptr[i] == MAP_FAILED || !mapping->ptr[i])
      return false;
  }
  if (!output) {
    v4l2_exportbuffer exp = {};
    exp.type = buffer_type;
    exp.index = index;
    exp.flags = O_CLOEXEC;
    if (!v4l2_ctx->IoCtrl(VIDIOC_EXPBUF, &exp)) {
      mapping->dmafd = exp.fd;
      buffer.SetFD(exp.fd);
    }
  }
  buffer.SetPtr(mapping->ptr[0]);
  buffer.SetSize(mapping->length[0]);
  if (plane_cnt > 1) {
    buffer.SetDbgInfo(mapping->ptr[1]);
    buffer.SetDbgInfoSize(mapping->length[1]);
  }
  buffer.SetUserData(mapping);
  return true;
}

int V4L2Stream::Close() {
  if (v4l2_ctx) {
    v4l2_ctx->Stop();
    v4l2_ctx = nullptr; // release reference
    RKMEDIA_LOGI("#V4L2Stream: v4l2 ctx reset to nullptr!\n");
  }
  fd = -1;
  return 0;
}

int V4L2Stream::IoCtrl(unsigned long int request, ...) {
  if (!v4l2_ctx)
    return -EINVAL;
  va_list vl;

  switch (request) {
  case S_SUB_REQUEST: {
    va_start(vl, request);
    void *arg = va_arg(vl, void *);
    va_end(vl);
    auto sub = (SubRequest *)arg;
    if (!sub)
      return -EINVAL;
    return V4L2IoCtl(&vio, fd, sub->sub_request, sub->arg);
  }
  case S_STREAM_OFF: {
    return v4l2_ctx->Stop() ? 0 : -1;
  }
  case S_INSERT_USER_PICTURE: {
    va_start(vl, request);
    auto *arg = static_cast<UserPicArg *>(va_arg(vl, void *));
    va_end(vl);

    if (!arg)
      return -1;
    if (arg->data || arg->size) {
      if (!arg->data || !arg->size || pix_fmt == PIX_FMT_NONE ||
          arg->size != size_t(CalPixFmtSize(pix_fmt, width, height)))
        return -EINVAL;
      RKMEDIA_LOGI("V4L2: Insert user picture: ptr:%p, size:%zu\n", arg->data,
                   arg->size);
      auto mb = MediaBuffer::Alloc((size_t)arg->size,
                                   MediaBuffer::MemType::MEM_HARD_WARE);
      if (!mb || !mb->GetPtr())
        mb = MediaBuffer::Alloc(arg->size);
      if (!mb || !mb->GetPtr()) {
        RKMEDIA_LOGE("V4L2: Enable user picture: no mem left!\n");
        return -1;
      }
      mb->BeginCPUAccess(false);
      memcpy(mb->GetPtr(), arg->data, arg->size);
      mb->EndCPUAccess(false);
      mb->SetValidSize(arg->size);
      AutoLockMutex lock(param_mtx);
      user_picture = mb;
    } else {
      RKMEDIA_LOGI("V4L2: Reset user picture!\n");
      AutoLockMutex lock(param_mtx);
      user_picture.reset();
      enable_user_picture = false;
    }

    return 0;
  }
  case S_ENABLE_USER_PICTURE: {
    AutoLockMutex lock(param_mtx);
    if (!user_picture || !user_picture->GetValidSize()) {
      RKMEDIA_LOGE("V4L2: Enable user picture failed, Do insert first!\n");
      return -1;
    }
    RKMEDIA_LOGI("V4L2: Enable user picture!\n");
    enable_user_picture = 1;
    return 0;
  }
  case S_DISABLE_USER_PICTURE: {
    RKMEDIA_LOGI("V4L2: Disable user picture!\n");
    AutoLockMutex lock(param_mtx);
    enable_user_picture = 0;
    return 0;
  }
#ifdef RKMEDIA_RKRGA_ENABLED
  case S_RGA_LINE_INFO: {
    va_start(vl, request);
    void *arg = va_arg(vl, void *);
    va_end(vl);
    ImageBorder *line = (ImageBorder *)arg;
    if (!line || (line->enable && (pix_fmt == PIX_FMT_NONE ||
                                   !FitsFrame(*line, width, height))))
      return -EINVAL;
    AutoLockMutex lock(param_mtx);
    for (auto it = lines.begin(); it != lines.end(); ++it) {
      ImageBorder &l = *it;
      if (l.id == line->id) {
        if (line->enable)
          l = *line;
        else
          lines.erase(it);
        return 0;
      }
    }
    if (line->enable)
      lines.push_back(*line);
    return 0;
  }
  case S_RGA_OSD_INFO: {
    va_start(vl, request);
    void *arg = va_arg(vl, void *);
    va_end(vl);
    ImageOsd *osd = (ImageOsd *)arg;
    if (!osd || (osd->enable && (pix_fmt == PIX_FMT_NONE ||
                                 !FitsFrame(*osd, width, height))))
      return -EINVAL;
    Overlay entry = {};
    if (osd->enable) {
      const int status = CopyOverlay(*osd, SIZE_MAX, entry.info, entry.pixels);
      if (status)
        return status;
    }
    AutoLockMutex lock(param_mtx);
    if (osd->enable)
      osds[osd->id] = std::move(entry);
    else
      osds.erase(osd->id);
    return 0;
  }
#endif
  }
  return -1;
}

} // namespace easymedia
