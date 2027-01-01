// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <limits.h>
#include <new>
#include <unordered_map>

#include "rkmedia_buffer.h"
#include "image.h"
#include "rkmedia_buffer_impl.h"
#include "rkmedia_utils.h"
#include "rkmedia_venc.h"

#ifdef MOD_TAG
#undef MOD_TAG
#endif
#define MOD_TAG RK_ID_VB

void *RK_MPI_MB_GetPtr(MEDIA_BUFFER mb) {
  if (!mb)
    return NULL;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  return mb_impl->ptr;
}

int RK_MPI_MB_GetFD(MEDIA_BUFFER mb) {
  if (!mb)
    return 0;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  return mb_impl->fd;
}

size_t RK_MPI_MB_GetSize(MEDIA_BUFFER mb) {
  if (!mb)
    return 0;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  return mb_impl->size;
}

MOD_ID_E RK_MPI_MB_GetModeID(MEDIA_BUFFER mb) {
  if (!mb)
    return RK_ID_UNKNOW;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  return mb_impl->mode_id;
}

RK_S16 RK_MPI_MB_GetChannelID(MEDIA_BUFFER mb) {
  if (!mb)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  return mb_impl->chn_id;
}

RK_U64 RK_MPI_MB_GetTimestamp(MEDIA_BUFFER mb) {
  if (!mb)
    return 0;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  return mb_impl->timestamp;
}

RK_S32 RK_MPI_MB_ReleaseBuffer(MEDIA_BUFFER mb) {
  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  if (!mb)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  if (mb_impl->outstanding)
    mb_impl->outstanding->fetch_sub(1, std::memory_order_relaxed);
  delete mb_impl;
  return RK_ERR_SYS_OK;
}

namespace {

using easymedia::MediaBuffer;

MediaBuffer::MemType MemoryType(RK_BOOL hardware) {
  return hardware ? MediaBuffer::MemType::MEM_HARD_WARE
                  : MediaBuffer::MemType::MEM_COMMON;
}

unsigned int MemoryFlags(RK_U16 flags) {
  if (flags & MB_FLAG_PHY_ADDR_CONSECUTIVE)
    return easymedia::ROCKCHIP_BO_CONTIG;
  if (flags & MB_FLAG_NOCACHED)
    return 0;
  return easymedia::ROCKCHIP_BO_CACHABLE;
}

MEDIA_BUFFER_IMPLE *MakeHandle(std::shared_ptr<MediaBuffer> storage,
                               MB_TYPE_E type) {
  if (!storage)
    return nullptr;
  auto *mb = new (std::nothrow) MEDIA_BUFFER_IMPLE;
  if (!mb)
    return nullptr;
  mb->ptr = storage->GetPtr();
  mb->fd = storage->GetFD();
  mb->type = type;
  if (type == MB_TYPE_AUDIO)
    storage->SetType(Type::Audio);
  mb->rkmedia_mb = std::move(storage);
  return mb;
}

int ImageLayout(const MB_IMAGE_INFO_S *info, int alignment, ImageInfo &out) {
  if (!info || !info->u32Width || !info->u32Height ||
      info->u32HorStride < info->u32Width ||
      info->u32VerStride < info->u32Height ||
      info->u32HorStride > INT_MAX || info->u32VerStride > INT_MAX)
    return 0;
  const auto fmt = StringToPixFmt(ImageTypeToString(info->enImgType).c_str());
  if (fmt == PIX_FMT_NONE)
    return 0;
  // Subsampled planes require complete chroma pairs, including padding.
  const bool yuv420 = fmt == PIX_FMT_NV12 || fmt == PIX_FMT_NV21 ||
                      fmt == PIX_FMT_YUV420P;
  const bool yuv422 = fmt == PIX_FMT_NV16 || fmt == PIX_FMT_NV61 ||
                      fmt == PIX_FMT_YUV422P || fmt == PIX_FMT_YUYV422 ||
                      fmt == PIX_FMT_UYVY422;
  if ((yuv420 && info->u32VerStride % 2) ||
      ((yuv420 || yuv422) && info->u32HorStride % 2))
    return 0;
  out = {fmt, static_cast<int>(info->u32Width),
         static_cast<int>(info->u32Height), static_cast<int>(info->u32HorStride),
         static_cast<int>(info->u32VerStride)};
  return CalPixFmtSize(out, alignment);
}

// A camera callback can own the capture lease in a derived destructor. Refer
// to the original object once, even after repeated conversions. Preserve the
// user pointer for clients that inspect the buffer's storage.
void InstallView(MEDIA_BUFFER_IMPLE &mb, std::shared_ptr<MediaBuffer> view) {
  if (mb.outstanding && !mb.is_view)
    view->SetUserData(std::shared_ptr<void>(mb.rkmedia_mb,
                                            mb.rkmedia_mb->GetUserData().get()));
  mb.rkmedia_mb = std::move(view);
  mb.is_view = true;
}

std::shared_ptr<MediaBuffer> CopyView(const MEDIA_BUFFER_IMPLE &mb) {
  const auto &src = *mb.rkmedia_mb;
  // C image handles and typed PCM outputs have the corresponding derived
  // objects. Encoded audio and caller-supplied PCM may use a plain buffer.
  if (mb.type == MB_TYPE_IMAGE)
    return std::make_shared<easymedia::ImageBuffer>(
        static_cast<const easymedia::ImageBuffer &>(src));
  if (src.GetSampleFormat() != SAMPLE_FMT_NONE)
    return std::make_shared<easymedia::SampleBuffer>(
        static_cast<const easymedia::SampleBuffer &>(src));
  return std::make_shared<MediaBuffer>(src);
}

// Output callbacks may share the same frame with downstream flows.
void DetachOutput(MEDIA_BUFFER_IMPLE &mb) {
  if (mb.outstanding && !mb.is_view)
    InstallView(mb, CopyView(mb));
}

RK_S32 SyncBuffer(MEDIA_BUFFER handle, bool readonly, bool start) {
  auto *mb = static_cast<MEDIA_BUFFER_IMPLE *>(handle);
  if (!mb || !mb->rkmedia_mb)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  return easymedia::SyncDmaBuffer(mb->rkmedia_mb->GetFD(), readonly, start)
             ? -RK_ERR_SYS_ERR_STATUS
             : RK_ERR_SYS_OK;
}

} // namespace

RK_S32 RK_MPI_MB_BeginCPUAccess(MEDIA_BUFFER mb, RK_BOOL bReadonly) {
  return SyncBuffer(mb, bReadonly, true);
}

RK_S32 RK_MPI_MB_EndCPUAccess(MEDIA_BUFFER mb, RK_BOOL bReadonly) {
  return SyncBuffer(mb, bReadonly, false);
}

MEDIA_BUFFER RK_MPI_MB_CreateAudioBuffer(RK_U32 size, RK_BOOL hardware) try {
  auto storage = size ? MediaBuffer::Alloc(size, MemoryType(hardware))
                      : std::make_shared<MediaBuffer>();
  return MakeHandle(std::move(storage), MB_TYPE_AUDIO);
} catch (const std::bad_alloc &) {
  return nullptr;
}

MEDIA_BUFFER RK_MPI_MB_CreateImageBuffer(MB_IMAGE_INFO_S *info, RK_BOOL hardware,
                                         RK_U8 flags) try {
  ImageInfo layout;
  const auto size = ImageLayout(info, 16, layout);
  if (!size)
    return nullptr;
  auto storage =
      MediaBuffer::Alloc2(size, MemoryType(hardware), MemoryFlags(flags));
  if (!storage.GetSize())
    return nullptr;
  auto *mb = MakeHandle(std::make_shared<easymedia::ImageBuffer>(storage, layout),
                        MB_TYPE_IMAGE);
  if (mb)
    mb->stImageInfo = *info;
  return mb;
} catch (const std::bad_alloc &) {
  return nullptr;
}

RK_S32 RK_MPI_MB_SetSize(MEDIA_BUFFER mb, RK_U32 size) try {
  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  if (!mb_impl || !mb_impl->rkmedia_mb || size > mb_impl->rkmedia_mb->GetSize())
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  DetachOutput(*mb_impl);
  mb_impl->size = size;
  mb_impl->rkmedia_mb->SetValidSize(size);

  return RK_ERR_SYS_OK;
} catch (const std::bad_alloc &) {
  return -RK_ERR_SYS_NOMEM;
}

RK_S32 RK_MPI_MB_SetTimestamp(MEDIA_BUFFER mb, RK_U64 timestamp) try {
  auto *mb_impl = static_cast<MEDIA_BUFFER_IMPLE *>(mb);
  if (!mb_impl || !mb_impl->rkmedia_mb)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  DetachOutput(*mb_impl);
  mb_impl->timestamp = timestamp;
  mb_impl->rkmedia_mb->SetUSTimeStamp(timestamp);

  return RK_ERR_SYS_OK;
} catch (const std::bad_alloc &) {
  return -RK_ERR_SYS_NOMEM;
}

RK_S32 RK_MPI_MB_GetFlag(MEDIA_BUFFER mb) {
  if (!mb)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;

  return mb_impl->flag;
}

RK_S32 RK_MPI_MB_GetTsvcLevel(MEDIA_BUFFER mb) {
  if (!mb)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;

  return mb_impl->tsvc_level;
}

RK_BOOL RK_MPI_MB_IsViFrame(MEDIA_BUFFER mb) {
  if (!mb)
    return RK_FALSE;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  if ((mb_impl->type != MB_TYPE_H264) && (mb_impl->type != MB_TYPE_H265))
    return RK_FALSE;

  if ((mb_impl->flag == VENC_NALU_PSLICE) && (mb_impl->tsvc_level == 0))
    return RK_TRUE;

  return RK_FALSE;
}

MEDIA_BUFFER RK_MPI_MB_CreateBuffer(RK_U32 size, RK_BOOL hardware,
                                    RK_U8 flags) try {
  if (!size)
    return nullptr;
  return MakeHandle(MediaBuffer::Alloc(size, MemoryType(hardware),
                                      MemoryFlags(flags)),
                    MB_TYPE_COMMON);
} catch (const std::bad_alloc &) {
  return nullptr;
}

MEDIA_BUFFER RK_MPI_MB_ConvertToImgBuffer(MEDIA_BUFFER handle,
                                          MB_IMAGE_INFO_S *info) try {
  auto *mb = static_cast<MEDIA_BUFFER_IMPLE *>(handle);
  if (!mb || !mb->rkmedia_mb)
    return nullptr;
  ImageInfo layout;
  const size_t size = ImageLayout(info, 1, layout);
  if (!size || size > mb->rkmedia_mb->GetSize())
    return nullptr;
  InstallView(*mb, std::make_shared<easymedia::ImageBuffer>(*mb->rkmedia_mb,
                                                            layout));
  mb->type = MB_TYPE_IMAGE;
  mb->stImageInfo = *info;
  return mb;
} catch (const std::bad_alloc &) {
  return nullptr;
}

MEDIA_BUFFER RK_MPI_MB_ConvertToAudBuffer(MEDIA_BUFFER handle) try {
  auto *mb = static_cast<MEDIA_BUFFER_IMPLE *>(handle);
  if (!mb || !mb->rkmedia_mb)
    return nullptr;
  if (mb->rkmedia_mb->GetType() != Type::Audio) {
    auto view = std::make_shared<MediaBuffer>(*mb->rkmedia_mb);
    view->SetType(Type::Audio);
    InstallView(*mb, std::move(view));
  }
  mb->type = MB_TYPE_AUDIO;
  return mb;
} catch (const std::bad_alloc &) {
  return nullptr;
}

RK_S32 RK_MPI_MB_GetImageInfo(MEDIA_BUFFER mb, MB_IMAGE_INFO_S *pstImageInfo) {
  if (!mb || !pstImageInfo)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  if (mb_impl->type != MB_TYPE_IMAGE)
    return -RK_ERR_SYS_NOT_PERM;

  *pstImageInfo = mb_impl->stImageInfo;
  return RK_ERR_SYS_OK;
}

RK_S32 RK_MPI_MB_TsNodeDump(MEDIA_BUFFER mb) {
  if (!mb)
    return -RK_ERR_SYS_ILLEGAL_PARAM;

#ifdef RKMEDIA_TIMESTAMP_DEBUG
  MEDIA_BUFFER_IMPLE *mb_impl = (MEDIA_BUFFER_IMPLE *)mb;
  if (mb_impl->rkmedia_mb)
    mb_impl->rkmedia_mb->TimeStampDump();
  return RK_ERR_SYS_OK;
#else
  return -RK_ERR_SYS_NOT_SUPPORT;
#endif
}

MEDIA_BUFFER RK_MPI_MB_Copy(MEDIA_BUFFER handle, RK_BOOL zero_copy) try {
  auto *src = static_cast<MEDIA_BUFFER_IMPLE *>(handle);
  if (!src || !src->rkmedia_mb || !zero_copy)
    return nullptr;
  // Share the storage, never the mutable C++ metadata sent to the next flow.
  auto view = CopyView(*src);
  auto *copy = new MEDIA_BUFFER_IMPLE(*src);
  InstallView(*copy, std::move(view));
  copy->outstanding = nullptr;
  return copy;
} catch (const std::bad_alloc &) {
  return nullptr;
}

namespace {

struct Pool {
  Pool(const MB_POOL_PARAM_S &params, int size, MB_TYPE_E media_type)
      : buffers(params.u32Cnt, size, MemoryType(params.bHardWare),
                MemoryFlags(params.u16Flag)),
        type(media_type) {}

  easymedia::BufferPool buffers;
  MB_TYPE_E type;
  MB_IMAGE_INFO_S image = {};
  ImageInfo layout = {};
};

// A getter may be waiting for a slot when the owner destroys the pool.
// Pin the full descriptor before waiting. Never hold this lock while calling
// the pool or the allocator for buffers.
struct PoolRegistry {
  std::mutex mutex;
  std::unordered_map<MEDIA_BUFFER_POOL, std::shared_ptr<Pool>> active;
};

PoolRegistry &Pools() {
  static PoolRegistry registry;
  return registry;
}

std::shared_ptr<Pool> LookupPool(MEDIA_BUFFER_POOL handle, bool remove) {
  auto &registry = Pools();
  std::lock_guard<std::mutex> lock(registry.mutex);
  auto it = registry.active.find(handle);
  if (it == registry.active.end())
    return nullptr;
  auto pool = it->second;
  if (remove)
    registry.active.erase(it);
  return pool;
}

} // namespace

MEDIA_BUFFER_POOL RK_MPI_MB_POOL_Create(MB_POOL_PARAM_S *params) try {
  if (!params || !params->u32Cnt || params->u32Cnt > INT_MAX)
    return nullptr;
  auto type = params->enMediaType;
  auto size = params->u32Size;
  // Legacy clients use VIDEO for raw frames and supply stImageInfo on
  // encoded types without a byte size.
  switch (type) {
  case MB_TYPE_H264:
  case MB_TYPE_H265:
  case MB_TYPE_JPEG:
  case MB_TYPE_MJPEG:
    if (!size)
      type = MB_TYPE_IMAGE;
    break;
  case MB_TYPE_VIDEO:
    type = MB_TYPE_IMAGE;
    break;
  case MB_TYPE_IMAGE:
  case MB_TYPE_AUDIO:
  case MB_TYPE_COMMON:
    break;
  default:
    return nullptr;
  }
  ImageInfo layout = {};
  if (type == MB_TYPE_IMAGE)
    size = ImageLayout(&params->stImageInfo, 16, layout);
  if (!size || size > INT_MAX)
    return nullptr;
  auto pool = std::make_shared<Pool>(*params, size, type);
  if (!pool->buffers.IsValid())
    return nullptr;
  if (type == MB_TYPE_IMAGE) {
    pool->image = params->stImageInfo;
    pool->layout = layout;
  }
  auto &registry = Pools();
  std::lock_guard<std::mutex> lock(registry.mutex);
  registry.active.emplace(pool.get(), pool);
  return pool.get();
} catch (const std::bad_alloc &) {
  return nullptr;
}

MEDIA_BUFFER RK_MPI_MB_POOL_GetBuffer(MEDIA_BUFFER_POOL handle,
                                      RK_BOOL block) try {
  auto pool = LookupPool(handle, false);
  if (!pool)
    return nullptr;
  auto storage = pool->buffers.GetBuffer(block == RK_TRUE);
  if (!storage)
    return nullptr;
  if (pool->type == MB_TYPE_IMAGE)
    storage = std::make_shared<easymedia::ImageBuffer>(*storage, pool->layout);
  auto *mb = MakeHandle(std::move(storage), pool->type);
  if (mb && pool->type == MB_TYPE_IMAGE)
    mb->stImageInfo = pool->image;
  return mb;
} catch (const std::bad_alloc &) {
  return nullptr;
}

RK_S32 RK_MPI_MB_POOL_Destroy(MEDIA_BUFFER_POOL handle) {
  auto pool = LookupPool(handle, true);
  if (!pool)
    return -RK_ERR_SYS_ILLEGAL_PARAM;
  pool->buffers.Close();
  return RK_ERR_SYS_OK;
}
