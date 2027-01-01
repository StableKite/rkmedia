// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "mpp_decoder.h"
#include "../parse_number.h"

#include <assert.h>
#include <unistd.h>

#include "buffer.h"
#ifdef RKMEDIA_MPP_HAS_DEC_BACKEND
#include <rk_mpp_cfg.h>
#endif

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_VDEC

namespace easymedia {

MPPDecoder::MPPDecoder(const char *param)
    : output_format(PIX_FMT_NONE), fg_limit_num(kFRAMEGROUP_MAX_FRAMES),
      need_split(1), timeout(MPP_POLL_NON_BLOCK),
      coding_type(MPP_VIDEO_CodingUnused), support_sync(true),
      support_async(true) {
  MediaConfig &cfg = GetConfig();
  ImageInfo &img_info = cfg.img_cfg.image_info;
  img_info.pix_fmt = PIX_FMT_NONE;
  cfg.type = Type::None;
  std::map<std::string, std::string> params;
  std::list<std::pair<const std::string, std::string &>> req_list;
  std::string input_data_type;
  std::string output_data_type;
  std::string limit_max_frame_num;
  std::string split_mode;
  std::string stimeout;
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_INPUTDATATYPE, input_data_type));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_OUTPUTDATATYPE, output_data_type));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_MPP_GROUP_MAX_FRAMES, limit_max_frame_num));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_MPP_SPLIT_MODE, split_mode));
  req_list.push_back(std::pair<const std::string, std::string &>(
      KEY_OUTPUT_TIMEOUT, stimeout));

  if (!param || !parse_media_param_match(param, params, req_list) ||
      input_data_type.empty()) {
    RKMEDIA_LOGI("missing %s\n", KEY_INPUTDATATYPE);
    return;
  }
  if (!output_data_type.empty()) {
    output_format = StringToPixFmt(output_data_type.c_str());
    if (output_format == PIX_FMT_NONE) {
      RKMEDIA_LOGI("invalid output format %s\n", output_data_type.c_str());
      return;
    }
  }
  if (!limit_max_frame_num.empty()) {
    int limit;
    if (!ParseInt(limit_max_frame_num, limit) || (limit > 0 && limit <= 3)) {
      RKMEDIA_LOGI("invalid framegroup limit\n");
      return;
    }
    fg_limit_num = limit;
  }
  if (!split_mode.empty()) {
    int split;
    if (!ParseInt(split_mode, split) || (split != 0 && split != 1))
      return;
    need_split = split;
  }
  if (!stimeout.empty()) {
    int tout;
    if (!ParseInt(stimeout, tout) || tout > MPP_POLL_MAX)
      return;
    timeout = tout < 0 ? MPP_POLL_BLOCK : static_cast<MppPollType>(tout);
  }
  // Init is called after construction even if an earlier parameter failed.
  coding_type = GetMPPCodingType(input_data_type);
}

bool MPPDecoder::Init() {
  if (coding_type == MPP_VIDEO_CodingUnused)
    return false;
  if (coding_type == MPP_VIDEO_CodingMJPEG) {
    // now mpp jpegd can not be async
    support_async = false;
  }
  auto context = std::make_shared<MPPContext>();
  MppApi *mpi = nullptr;
  MPP_RET ret = mpp_create(&context->ctx, &mpi);
  if (ret != MPP_OK || !context->ctx || !mpi) {
    RKMEDIA_LOGI("mpp_create failed\n");
    return false;
  }
  MppCtx ctx = context->ctx;

  MppParam param = NULL;

  if (need_split) {
    param = &need_split;
    ret = mpi->control(ctx, MPP_DEC_SET_PARSER_SPLIT_MODE, param);
    RKMEDIA_LOGI("mpi control MPP_DEC_SET_PARSER_SPLIT_MODE ret = %d\n", ret);
    if (MPP_OK != ret)
      return false;
  }

  ret = mpp_init(ctx, MPP_CTX_DEC, coding_type);
  if (ret != MPP_OK) {
    RKMEDIA_LOGI("mpp_init dec failed with type %d\n", coding_type);
    return false;
  }
  context->mpi = mpi;

#ifdef RKMEDIA_MPP_HAS_DEC_BACKEND
  // Ask the initialized context. Codec support and SoC capabilities cannot
  // tell us whether this particular decoder selected a software backend.
  host_jpeg = false;
  backend_id = 0;
  if (coding_type == MPP_VIDEO_CodingMJPEG) {
    RK_U32 backend = 0;
    if (mpi->control(ctx, MPP_DEC_GET_BACKEND, &backend) == MPP_OK) {
      RKMEDIA_LOGI("MPP_DEC_GET_BACKEND=%u\n", backend);
      backend_id = backend;
      host_jpeg = backend == MPP_DEC_BACKEND_FULLVPU;
      if (host_jpeg && output_format == PIX_FMT_NONE)
        output_format = PIX_FMT_NV12;
    }
  }
#endif
  if (timeout != MPP_POLL_NON_BLOCK) {
    // if timeout is MPP_POLL_BLOCK, some codec need a whole key frame with
    // extradata, such as, h264 need spspps+I frame as once input
    RK_U32 to = timeout;
    param = &to;
    ret = mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, param);
    RKMEDIA_LOGI("mpi set output timeout = %d, ret = %d\n", timeout, ret);
    if (MPP_OK != ret)
      return false;
  }

  if (!host_jpeg && fg_limit_num > 0) {
    ret = mpp_buffer_group_get_internal(&context->frame_group,
                                        MPP_BUFFER_TYPE_ION);
    if (ret != MPP_OK) {
      RKMEDIA_LOGI("Failed to retrieve buffer group (ret = %d)\n", ret);
      return false;
    }
    ret = mpi->control(ctx, MPP_DEC_SET_EXT_BUF_GROUP, context->frame_group);
    if (ret != MPP_OK) {
      RKMEDIA_LOGI("Failed to assign buffer group (ret = %d)\n", ret);
      return false;
    }
    ret = mpp_buffer_group_limit_config(context->frame_group, 0, fg_limit_num);
    if (ret != MPP_OK) {
      RKMEDIA_LOGI("Failed to set buffer group limit (ret = %d)\n", ret);
      return false;
    }
    RKMEDIA_LOGI("mpi set group limit = %d\n", fg_limit_num);
  }

  if (coding_type == MPP_VIDEO_CodingMJPEG && output_format != PIX_FMT_NONE) {
    auto oformat = ConvertToMppPixFmt(output_format);
    if (oformat == static_cast<MppFrameFormat>(-1)) {
      RKMEDIA_LOGI("unsupport set output format=%s\n",
                   PixFmtToString(output_format));
      return false;
    }
    ret = mpi->control(ctx, MPP_DEC_SET_OUTPUT_FORMAT, &oformat);
    if (ret != MPP_OK) {
      RKMEDIA_LOGI("Failed to set output format (ret = %d)\n", ret);
      return false;
    }
  }

  mpp_ctx = std::move(context);
  return true;
}

class MPPFrameContext {
public:
  MPPFrameContext(std::shared_ptr<MPPContext> ctx, MppFrame f)
      : mctx(ctx), frame(f) {}
  ~MPPFrameContext() {
    if (frame)
      mpp_frame_deinit(&frame);
  }

private:
  std::shared_ptr<MPPContext> mctx;
  MppFrame frame;
};

static int __free_mppframecontext(void *p) {
  assert(p);
  delete (MPPFrameContext *)p;
  return 0;
}

// frame may be deinit here or depends on ImageBuffer
static int SetImageBufferWithMppFrame(std::shared_ptr<ImageBuffer> ib,
                                      std::shared_ptr<MPPContext> mctx,
                                      MppFrame &frame, bool copy_output = false) {
  const MppBuffer buffer = mpp_frame_get_buffer(frame);
  if (!buffer || mpp_buffer_get_size(buffer) == 0) {
    RKMEDIA_LOGI("Failed to retrieve the frame buffer\n");
    return -EFAULT;
  }
  ImageInfo &info = ib->GetImageInfo();
  info.pix_fmt = ConvertToPixFmt(mpp_frame_get_fmt(frame));
  info.width = mpp_frame_get_width(frame);
  info.height = mpp_frame_get_height(frame);
  info.vir_width = mpp_frame_get_hor_stride(frame);
  info.vir_height = mpp_frame_get_ver_stride(frame);
  size_t size = CalPixFmtSize(info);
  auto pts = mpp_frame_get_pts(frame);
  bool eos = mpp_frame_get_eos(frame) ? true : false;
  if (!size || size > mpp_buffer_get_size(buffer))
    return -EINVAL;
  if (!ib->GetSize()) {
    MPPFrameContext *ctx = new MPPFrameContext(mctx, frame);
    if (!ctx) {
      LOG_NO_MEMORY();
      return -ENOMEM;
    }
    ib->SetFD(mpp_buffer_get_fd(buffer));
    ib->SetPtr(mpp_buffer_get_ptr(buffer));
    ib->SetSize(mpp_buffer_get_size(buffer));
    ib->SetUserData(ctx, __free_mppframecontext);
  } else {
    if (ib->GetSize() < size)
      return -ENOSPC;
    if (copy_output || !ib->IsHwBuffer()) {
      MediaBuffer src(mpp_buffer_get_ptr(buffer), size, mpp_buffer_get_fd(buffer));
      if (!src.GetPtr() || !ib->GetPtr())
        return -EINVAL;
      src.BeginCPUAccess(true);
      ib->BeginCPUAccess(false);
      memcpy(ib->GetPtr(), src.GetPtr(), size);
      ib->EndCPUAccess(false);
      src.EndCPUAccess(true);
    }
    mpp_frame_deinit(&frame);
  }
  ib->SetValidSize(size);
  ib->SetUSTimeStamp(pts);
  ib->SetEOF(eos);

  return 0;
}

// The JPEG slot is larger than the visible NV12 payload. Read the SOF
// dimensions even for preallocated buffers, before handing them to MPP.
static bool JpegGeometry(const uint8_t *data, size_t size, int &w, int &h,
                         bool &full_chroma) {
  if (size < 4 || data[0] != 0xff || data[1] != 0xd8)
    return false;
  size_t pos = 2;
  while (pos < size && data[pos] == 0xff) {
    while (pos < size && data[pos] == 0xff)
      ++pos;
    if (size - pos < 3)
      return false;
    const int marker = data[pos++];
    if (marker == 0xd9 || marker == 0xda)
      return false;
    const size_t len = (data[pos] << 8) | data[pos + 1];
    if (len < 2 || len > size - pos)
      return false;
    if ((marker & 0xf0) == 0xc0 && marker != 0xc4 && marker != 0xc8 &&
        marker != 0xcc) {
      if (len < 11)
        return false;
      h = (data[pos + 3] << 8) | data[pos + 4];
      w = (data[pos + 5] << 8) | data[pos + 6];
      full_chroma = data[pos + 7] > 1 && data[pos + 9] == 0x11;
      return w > 0 && h > 0;
    }
    pos += len;
  }
  return false;
}

static MPP_RET InitJpegOutput(MppBuffer &buffer, MediaBuffer &input,
                              const std::shared_ptr<MediaBuffer> &output,
                              PixelFormat fmt, bool &copy_output) {
  auto image = std::static_pointer_cast<ImageBuffer>(output);
  int w = image->GetVirWidth(), h = image->GetVirHeight();
  bool full_chroma = true;
  if (input.GetPtr()) {
    input.BeginCPUAccess(true);
    bool valid = JpegGeometry(static_cast<const uint8_t *>(input.GetPtr()),
                              input.GetValidSize(), w, h, full_chroma);
    input.EndCPUAccess(true);
    if (!valid)
      return MPP_NOK;
  }
  // MPP reserves more than 1.5 bytes/pixel even for 4:2:0. Account
  // for 4:2:2, 4:4:4 and optional RGB conversion on other SoCs.
  PixelFormat slot = PIX_FMT_ARGB8888;
  if (fmt == PIX_FMT_NV12 || fmt == PIX_FMT_NV21)
    slot = full_chroma ? PIX_FMT_RGB888 : PIX_FMT_NV16;
  const size_t capacity = CalPixFmtSize(slot, w, h, 16);
  if (!capacity)
    return MPP_NOK;
  if (image->IsHwBuffer() && image->GetSize() >= capacity)
    return init_mpp_buffer(buffer, output, image->GetSize());

  // A legacy caller may provide only enough space for the actual pixels.
  // Decode into an internal slot and copy just the payload in that case.
  copy_output = image->GetSize() != 0;
  if (copy_output && !image->GetPtr())
    return MPP_NOK;
  return mpp_buffer_get(NULL, &buffer, capacity);
}

#ifdef RKMEDIA_MPP_HAS_DEC_BACKEND
namespace {
// A NORMAL buffer imports host memory. Its MPP handle is not a DMA-BUF fd.
// Keep the storage alive until the synchronous job and all imports finish.
struct JpegJob {
  MppBufferGroup group = nullptr;
  MppBuffer source = nullptr, target = nullptr;
  MppPacket packet = nullptr;
  MppFrame frame = nullptr;
  ~JpegJob() {
    if (frame)
      mpp_frame_deinit(&frame);
    if (packet)
      mpp_packet_deinit(&packet);
    if (target)
      mpp_buffer_put(target);
    if (source)
      mpp_buffer_put(source);
    if (group)
      mpp_buffer_group_put(group);
  }

  bool Import(MediaBuffer &memory, size_t size, MppBuffer &buffer) {
    MppBufferInfo info = {};
    info.type = MPP_BUFFER_TYPE_NORMAL;
    info.ptr = memory.GetPtr();
    info.fd = -1;
    info.size = size;
    return mpp_buffer_import_with_tag(group, &info, &buffer, "rkmedia",
                                      "JPEG") == MPP_OK;
  }
};

static int DecodeHostJpeg(MPPContext &ctx, MediaBuffer &input, ImageBuffer &out) {
  if (!input.GetPtr() || (out.GetSize() && !out.GetPtr()) ||
      input.GetValidSize() > INT_MAX)
    return -EINVAL;

  struct ReadAccess {
    explicit ReadAccess(MediaBuffer &buffer) : mb(buffer) { mb.BeginCPUAccess(true); }
    ~ReadAccess() { mb.EndCPUAccess(true); }
    MediaBuffer &mb;
  } access(input);
  const size_t length = input.GetValidSize();
  int w, h;
  bool full_chroma;
  if (!JpegGeometry(static_cast<const uint8_t *>(input.GetPtr()), length, w, h,
                    full_chroma))
    return -EINVAL;
  const int capacity = CalPixFmtSize(PIX_FMT_RGB888, w, h, 16);
  if (!capacity)
    return -EINVAL;
  // Decode into a private slot. Never expose a partial frame or modify
  // caller-owned pixels on a parse error.
  auto storage = MediaBuffer::Alloc(capacity);
  if (!storage || !storage->GetPtr())
    return -ENOMEM;

  JpegJob job;
  if (mpp_buffer_group_get_external(&job.group, MPP_BUFFER_TYPE_NORMAL) ||
      !job.Import(input, length, job.source) ||
      !job.Import(*storage, capacity, job.target) ||
      mpp_packet_init_with_buffer(&job.packet, job.source) ||
      mpp_frame_init(&job.frame))
    return -EIO;
  mpp_frame_set_buffer(job.frame, job.target);
  mpp_packet_set_length(job.packet, length);
  mpp_packet_set_pts(job.packet, input.GetUSTimeStamp());
  if (input.IsEOF())
    mpp_packet_set_eos(job.packet);
  if (mpp_meta_set_frame(mpp_packet_get_meta(job.packet), KEY_OUTPUT_FRAME,
                         job.frame) ||
      ctx.mpi->decode_put_packet(ctx.ctx, job.packet))
    return -EIO;
  MppFrame frame = nullptr;
  if (ctx.mpi->decode_get_frame(ctx.ctx, &frame) || frame != job.frame) {
    ctx.mpi->reset(ctx.ctx);
    if (frame && frame != job.frame)
      mpp_frame_deinit(&frame);
    return -EIO;
  }
  MppPacket packet = nullptr;
  if (mpp_meta_get_packet(mpp_frame_get_meta(frame), KEY_INPUT_PACKET, &packet) ||
      packet != job.packet || mpp_frame_get_errinfo(frame) ||
      mpp_frame_get_discard(frame) || mpp_frame_get_fmt(frame) != MPP_FMT_YUV420SP ||
      mpp_frame_get_width(frame) != static_cast<RK_U32>(w) ||
      mpp_frame_get_height(frame) != static_cast<RK_U32>(h))
    return -EINVAL;
  ImageInfo info = {PIX_FMT_NV12, w, h,
                    static_cast<int>(mpp_frame_get_hor_stride(frame)),
                    static_cast<int>(mpp_frame_get_ver_stride(frame))};
  const size_t size = CalPixFmtSize(info);
  if (info.vir_width < w || info.vir_height < h || !size ||
      mpp_frame_get_buffer(frame) != job.target ||
      size > storage->GetSize() || size > mpp_frame_get_buf_size(frame))
    return -EINVAL;
  if (!out.GetSize()) {
    out.SetPtr(storage->GetPtr());
    out.SetSize(storage->GetSize());
    out.SetFD(-1);
    out.SetUserData(storage->GetUserData());
  } else {
    if (out.GetSize() < size)
      return -ENOSPC;
    out.BeginCPUAccess(false);
    memcpy(out.GetPtr(), storage->GetPtr(), size);
    out.EndCPUAccess(false);
  }
  out.GetImageInfo() = info;
  out.SetValidSize(size);
  out.SetUSTimeStamp(mpp_frame_get_pts(frame));
  out.SetEOF(mpp_frame_get_eos(frame) != 0);
  return 0;
}
} // namespace
#endif

int MPPDecoder::Process(const std::shared_ptr<MediaBuffer> &input,
                        std::shared_ptr<MediaBuffer> &output,
                        std::shared_ptr<MediaBuffer> extra_output _UNUSED) {
  if (!support_sync) {
    errno = ENOSYS;
    return -ENOSYS;
  }

  if (!input || !input->IsValid())
    return 0;
  if (!output)
    return -EINVAL;
  if (output->GetType() != Type::Image) {
    RKMEDIA_LOGI("mpp decoder output must be image buffer\n");
    return -EINVAL;
  }

  MPP_RET ret;
  MppPacket packet = NULL;
  MppBuffer mpp_buf = NULL;
  MppFrame frame = NULL;
  MppTask task = NULL;
  MppFrame frame_out = NULL;
  MppCtx ctx = mpp_ctx->ctx;
  MppApi *mpi = mpp_ctx->mpi;
  bool copy_output = false;
  if (input->GetValidSize() > input->GetSize())
    return -EINVAL;

#ifdef RKMEDIA_MPP_HAS_DEC_BACKEND
  if (host_jpeg) {
    std::lock_guard<std::mutex> lock(jpeg_mutex);
    return DecodeHostJpeg(*mpp_ctx, *input, static_cast<ImageBuffer &>(*output));
  }
#endif
  ret = init_mpp_buffer_with_content(mpp_buf, input);
  if (ret || !mpp_buf) {
    RKMEDIA_LOGI("Failed to init MPP buffer with content (ret = %d)\n", ret);
    return -EFAULT;
  }
  ret = mpp_packet_init_with_buffer(&packet, mpp_buf);
  mpp_buffer_put(mpp_buf);
  mpp_buf = NULL;
  if (ret != MPP_OK) {
    RKMEDIA_LOGI("Failed to init MPP packet with buffer (ret = %d)\n", ret);
    goto out;
  }
  assert(packet);
  mpp_packet_set_length(packet, input->GetValidSize());
  mpp_packet_set_pts(packet, input->GetUSTimeStamp());
  if (input->IsEOF()) {
    RKMEDIA_LOGI("send eos packet to MPP\n");
    mpp_packet_set_eos(packet);
  }
  if (coding_type == MPP_VIDEO_CodingMJPEG) {
    ret = InitJpegOutput(mpp_buf, *input, output, output_format, copy_output);
  } else if (output->IsHwBuffer() && output->GetSize()) {
    ret = init_mpp_buffer(mpp_buf, output, output->GetSize());
  } else {
    goto out;
  }
  if (ret || !mpp_buf) {
    RKMEDIA_LOGI("Failed to init MPP buffer (ret = %d)\n", ret);
    goto out;
  }
  if (mpp_buf) {
    ret = mpp_frame_init(&frame);
    if (MPP_OK != ret) {
      RKMEDIA_LOGI("Failed mpp_frame_init (ret = %d)\n", ret);
      goto out;
    }

    // Advanced MJPEG decode uses a caller-supplied output frame.  Carry the
    // ImageBuffer geometry/format into MppFrame when it is known so modern
    // MPP can validate the external slot against the requested output format.
    if (coding_type == MPP_VIDEO_CodingMJPEG && output->GetType() == Type::Image) {
      auto image_output = std::static_pointer_cast<ImageBuffer>(output);
      const ImageInfo &info = image_output->GetImageInfo();
      const auto mpp_fmt = ConvertToMppPixFmt(info.pix_fmt);
      if (info.width > 0 && info.height > 0 && info.vir_width > 0 &&
          info.vir_height > 0 && mpp_fmt != static_cast<MppFrameFormat>(-1)) {
        mpp_frame_set_width(frame, info.width);
        mpp_frame_set_height(frame, info.height);
        mpp_frame_set_hor_stride(frame, info.vir_width);
        mpp_frame_set_ver_stride(frame, info.vir_height);
        mpp_frame_set_fmt(frame, static_cast<MppFrameFormat>(mpp_fmt));
      }
    }

    mpp_frame_set_buffer(frame, mpp_buf);
    mpp_buffer_put(mpp_buf);
    mpp_buf = NULL;
  }
  ret = mpi->poll(ctx, MPP_PORT_INPUT, MPP_POLL_MAX);
  if (ret) {
    RKMEDIA_LOGI("mpp input poll failed (ret = %d)\n", ret);
    goto out;
  }
  ret = mpi->dequeue(ctx, MPP_PORT_INPUT, &task);
  if (ret) {
    RKMEDIA_LOGI("mpp task input dequeue failed (ret = %d)\n", ret);
    goto out;
  }
  assert(task);
  mpp_task_meta_set_packet(task, KEY_INPUT_PACKET, packet);
  if (frame)
    mpp_task_meta_set_frame(task, KEY_OUTPUT_FRAME, frame);
  ret = mpi->enqueue(ctx, MPP_PORT_INPUT, task);
  if (ret) {
    RKMEDIA_LOGI("mpp task input enqueue failed (ret = %d)\n", ret);
    goto out;
  }
  ret = mpi->poll(ctx, MPP_PORT_OUTPUT, timeout != MPP_POLL_NON_BLOCK
                                            ? (MppPollType)timeout
                                            : MPP_POLL_MAX);
  if (ret) {
    RKMEDIA_LOGI("mpp output poll failed (ret = %d)\n", ret);
    goto out;
  }
  ret = mpi->dequeue(ctx, MPP_PORT_OUTPUT, &task);
  if (ret) {
    RKMEDIA_LOGI("mpp task output dequeue failed (ret = %d)\n", ret);
    goto out;
  }
  mpp_packet_deinit(&packet);
  if (!task)
    goto out;
  mpp_task_meta_get_frame(task, KEY_OUTPUT_FRAME, &frame_out);
  assert(frame_out == frame); // one in, one out
  ret = mpi->enqueue(ctx, MPP_PORT_OUTPUT, task);
  if (ret)
    RKMEDIA_LOGI("mpp task output enqueue failed\n");
  if (mpp_frame_get_errinfo(frame_out)) {
    RKMEDIA_LOGI("Received a errinfo frame.\n");
    goto out;
  }
  if (SetImageBufferWithMppFrame(std::static_pointer_cast<ImageBuffer>(output),
                                 mpp_ctx, frame, copy_output))
    goto out;

  return 0;

out:
  if (mpp_buf)
    mpp_buffer_put(mpp_buf);
  if (packet)
    mpp_packet_deinit(&packet);
  if (frame)
    mpp_frame_deinit(&frame);
  return -EFAULT;
}

int MPPDecoder::SendInput(const std::shared_ptr<MediaBuffer> &input) {
  if (!support_async) {
    errno = ENOSYS;
    return -ENOSYS;
  }
  if (!input)
    return 0;
  int fret = 0;
  MPP_RET ret;
  MppPacket packet = NULL;
  void *buffer = input->GetPtr();
  size_t size = input->GetValidSize();
  if (size > input->GetSize() || (size && !buffer))
    return -EINVAL;

  ret = mpp_packet_init(&packet, buffer, size);
  if (ret != MPP_OK) {
    RKMEDIA_LOGI("Failed to init MPP packet (ret = %d)\n", ret);
    return -EFAULT;
  }
  mpp_packet_set_pts(packet, input->GetUSTimeStamp());
  if (input->IsEOF()) {
    RKMEDIA_LOGI("send eos packet to MPP\n");
    mpp_packet_set_eos(packet);
  }
  ret = mpp_ctx->mpi->decode_put_packet(mpp_ctx->ctx, packet);
  if (ret != MPP_OK) {
    if (ret == MPP_ERR_BUFFER_FULL) {
      // RKMEDIA_LOGI("Buffer full writing %d bytes to decoder\n", size);
      fret = -EAGAIN;
    } else {
      RKMEDIA_LOGI("Failed to put a packet to MPP (ret = %d)\n", ret);
      fret = -EFAULT;
    }
  }
  mpp_packet_deinit(&packet);

  return fret;
}

std::shared_ptr<MediaBuffer> MPPDecoder::FetchOutput() {
  MppFrame mppframe = NULL;
  MppCtx ctx = mpp_ctx->ctx;
  MppApi *mpi = mpp_ctx->mpi;
RETRY_GET_FRAME:
  MPP_RET ret = mpi->decode_get_frame(ctx, &mppframe);
  errno = 0;
  RKMEDIA_LOGD("decode_get_frame ret = %d, mpp frame is %p\n", ret, mppframe);
  if (ret != MPP_OK) {
    if (ret != MPP_ERR_TIMEOUT)
      RKMEDIA_LOGI("Failed to get a frame from MPP (ret = %d)\n", ret);
    return nullptr;
  }
  if (!mppframe) {
    // RKMEDIA_LOGI("mppframe is NULL\n", mppframe);
    return nullptr;
  }
  if (mpp_frame_get_info_change(mppframe)) {
    MediaConfig &cfg = GetConfig();
    ImageInfo &img_info = cfg.img_cfg.image_info;
    img_info.pix_fmt = ConvertToPixFmt(mpp_frame_get_fmt(mppframe));
    img_info.width = mpp_frame_get_width(mppframe);
    img_info.height = mpp_frame_get_height(mppframe);
    img_info.vir_width = mpp_frame_get_hor_stride(mppframe);
    img_info.vir_height = mpp_frame_get_ver_stride(mppframe);
    mpp_frame_deinit(&mppframe);
    mppframe = NULL;
    cfg.type = Type::Image;
    ret = mpi->control(ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL);
    if (ret != MPP_OK)
      RKMEDIA_LOGI("info change ready failed ret = %d\n", ret);
    RKMEDIA_LOGI("MppDec Info change get, %dx%d in (%dx%d)\n", img_info.width,
                 img_info.height, img_info.vir_width, img_info.vir_height);

    // Decoder in Blocking mode, and need_split = 0.
    // This means that the decoder is in single-frame input and single-frame
    // output mode, and it cannot output an empty buffer in this mode.
    if ((timeout == MPP_POLL_BLOCK) && (need_split == 0))
      goto RETRY_GET_FRAME;

    // return a zero size buffer, but contain image info
    auto mb = std::make_shared<ImageBuffer>();
    if (!mb) {
      errno = ENOMEM;
      goto out;
    }
    mb->GetImageInfo() = img_info;
    return mb;
  } else if (mpp_frame_get_eos(mppframe)) {
    RKMEDIA_LOGI("Received EOS frame.\n");
    auto mb = std::make_shared<ImageBuffer>();
    if (!mb) {
      errno = ENOMEM;
      goto out;
    }

    // MPP may mark the final decoded image itself as EOS.  Do not discard
    // that image: short streams (including one-frame validation streams)
    // can otherwise return only an empty EOF buffer to the caller.
    const MppBuffer frame_buffer = mpp_frame_get_buffer(mppframe);
    if (frame_buffer && mpp_buffer_get_size(frame_buffer) > 0) {
      if (SetImageBufferWithMppFrame(mb, mpp_ctx, mppframe))
        goto out;
      mb->SetEOF(true);
      return mb;
    }

    mb->SetUSTimeStamp(mpp_frame_get_pts(mppframe));
    mb->SetEOF(true);
    mpp_frame_deinit(&mppframe);
    return mb;
  } else if (mpp_frame_get_discard(mppframe)) {
    RKMEDIA_LOGI("Received a discard frame.\n");
    goto out;
  } else if (mpp_frame_get_errinfo(mppframe)) {
    RKMEDIA_LOGI("Received a errinfo frame.\n");
    goto out;
  } else {
    auto mb = std::make_shared<ImageBuffer>();
    if (!mb) {
      errno = ENOMEM;
      goto out;
    }
    if (SetImageBufferWithMppFrame(mb, mpp_ctx, mppframe))
      goto out;

    return mb;
  }

out:
  mpp_frame_deinit(&mppframe);
  return nullptr;
}

static int DecodeJpeg(const void *jpeg, size_t length, int64_t pts,
                      void *output, size_t capacity, JpegDecodeResult &result) {
  if (!jpeg || length < 4 || length > INT_MAX || (!output && capacity))
    return -EINVAL;
  const auto *data = static_cast<const uint8_t *>(jpeg);
  int width, height;
  bool full_chroma;
  if (data[length - 2] != 0xff || data[length - 1] != 0xd9 ||
      !JpegGeometry(data, length, width, height, full_chroma))
    return -EINVAL;

  MPPDecoder decoder(KEY_INPUTDATATYPE "=" IMAGE_JPEG "\n"
                     KEY_OUTPUTDATATYPE "=" IMAGE_NV12 "\n"
                     KEY_MPP_SPLIT_MODE "=0\n");
  if (!decoder.Init())
    return -EIO;
  result.backend = decoder.Backend();
  // MPP packet buffers are mutable. Keep the caller's bytes read-only.
  auto packet = MediaBuffer::Alloc(length);
  if (!packet || !packet->GetPtr())
    return -ENOMEM;
  memcpy(packet->GetPtr(), data, length);
  packet->SetValidSize(length);
  packet->SetUSTimeStamp(pts);
  std::shared_ptr<MediaBuffer> frame = std::make_shared<ImageBuffer>();
  const int status = decoder.Process(packet, frame, nullptr);
  if (status)
    return status;
  auto &image = static_cast<ImageBuffer &>(*frame);
  const auto &info = image.GetImageInfo();
  const int chroma_width = (width + 1) & ~1;
  const int chroma_height = (height + 1) / 2;
  if (info.pix_fmt != PIX_FMT_NV12 || info.width != width ||
      info.height != height || info.vir_width < chroma_width ||
      info.vir_height < height || !image.GetPtr())
    return -EIO;
  const size_t stride = info.vir_width;
  const uint64_t end = uint64_t(stride) *
                       (uint64_t(info.vir_height) + chroma_height - 1) +
                       chroma_width;
  if (end > image.GetValidSize() || end > image.GetSize())
    return -EIO;
  result.width = result.y_stride = width;
  result.height = height;
  result.uv_stride = chroma_width;
  result.bytes = size_t(width) * height + size_t(chroma_width) * chroma_height;
  result.pts = image.GetUSTimeStamp();
  if (capacity < result.bytes)
    return -ENOSPC;

  image.BeginCPUAccess(true);
  const auto *src = static_cast<const uint8_t *>(image.GetPtr());
  auto *dst = static_cast<uint8_t *>(output);
  for (int y = 0; y < height; ++y) {
    memcpy(dst, src + y * stride, width);
    dst += width;
  }
  src += stride * info.vir_height;
  for (int y = 0; y < chroma_height; ++y) {
    memcpy(dst, src + y * stride, chroma_width);
    dst += chroma_width;
  }
  image.EndCPUAccess(true);
  return 0;
}

int DecodeJpegToNv12(const void *jpeg, size_t length, int64_t pts,
                     void *output, size_t capacity, JpegDecodeResult &result) {
  result = {};
  try {
    result.error = DecodeJpeg(jpeg, length, pts, output, capacity, result);
  } catch (const std::bad_alloc &) {
    result.error = -ENOMEM;
  }
  return result.error;
}

DEFINE_VIDEO_DECODER_FACTORY(MPPDecoder)
const char *FACTORY(MPPDecoder)::ExpectedInputDataType() {
  return TYPENEAR(IMAGE_JPEG) TYPENEAR(VIDEO_H264) TYPENEAR(VIDEO_H265);
}
const char *FACTORY(MPPDecoder)::OutPutDataType() { return IMAGE_NV12; }

} // namespace easymedia
