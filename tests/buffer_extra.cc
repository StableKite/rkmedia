#include "check.h"
#include "rkmedia_api.h"
#include "../src/c_api/rkmedia_buffer_impl.h"

#include <climits>
#include <thread>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

using namespace easymedia;

static MEDIA_BUFFER_IMPLE *Handle(MEDIA_BUFFER mb) {
  CHECK(mb);
  return static_cast<MEDIA_BUFFER_IMPLE *>(mb);
}

static void TestViews() {
  MB_IMAGE_INFO_S info = {12, 14, 16, 16, IMAGE_TYPE_NV12};
  auto *original = Handle(RK_MPI_MB_CreateImageBuffer(&info, RK_FALSE, 0));
  CHECK(!RK_MPI_MB_SetSize(original, 384));
  CHECK(!RK_MPI_MB_SetTimestamp(original, 77));
  auto *copy = Handle(RK_MPI_MB_Copy(original, RK_TRUE));
  CHECK(!RK_MPI_MB_Copy(original, RK_FALSE));
  CHECK(copy->ptr == original->ptr && copy->fd == original->fd);
  CHECK(!RK_MPI_MB_SetSize(copy, 192));
  CHECK(!RK_MPI_MB_SetTimestamp(copy, 456));
  CHECK(original->rkmedia_mb->GetValidSize() == 384);
  CHECK(original->rkmedia_mb->GetUSTimeStamp() == 77);
  CHECK(RK_MPI_MB_GetTimestamp(original) == 77);
  CHECK(copy->rkmedia_mb->GetValidSize() == 192);
  CHECK(copy->rkmedia_mb->GetUSTimeStamp() == 456);
  CHECK(copy->rkmedia_mb->GetPixelFormat() == PIX_FMT_NV12);
  CHECK(static_cast<ImageBuffer &>(*copy->rkmedia_mb).GetWidth() == 12);
  CHECK(RK_MPI_MB_ConvertToAudBuffer(copy) == copy);
  CHECK(RK_MPI_MB_GetImageInfo(copy, &info) == -RK_ERR_SYS_NOT_PERM);
  CHECK(!RK_MPI_MB_GetImageInfo(original, &info));
  CHECK(original->rkmedia_mb->GetType() == Type::Image);
  CHECK(copy->rkmedia_mb->GetType() == Type::Audio);
  CHECK(RK_MPI_MB_ConvertToImgBuffer(copy, &info) == copy);
  CHECK(!RK_MPI_MB_ReleaseBuffer(original));
  CHECK(!RK_MPI_MB_ReleaseBuffer(copy));

  auto *audio = Handle(RK_MPI_MB_CreateAudioBuffer(128, RK_FALSE));
  SampleInfo samples = {SAMPLE_FMT_S16, 2, 48000, 32};
  audio->rkmedia_mb = std::make_shared<SampleBuffer>(*audio->rkmedia_mb, samples);
  auto *second = Handle(RK_MPI_MB_Copy(audio, RK_TRUE));
  CHECK(second->rkmedia_mb->GetSampleFormat() == SAMPLE_FMT_S16);
  CHECK(static_cast<SampleBuffer &>(*second->rkmedia_mb).GetSamples() == 32);
  std::thread a([&] {
    for (unsigned i = 1; i <= 500; ++i)
      CHECK(!RK_MPI_MB_SetTimestamp(audio, i));
  });
  for (unsigned i = 501; i <= 1000; ++i)
    CHECK(!RK_MPI_MB_SetTimestamp(second, i));
  a.join();
  CHECK(audio->rkmedia_mb->GetUSTimeStamp() == 500);
  CHECK(second->rkmedia_mb->GetUSTimeStamp() == 1000);
  CHECK(!RK_MPI_MB_ReleaseBuffer(audio));
  CHECK(!RK_MPI_MB_ReleaseBuffer(second));
}

// Capture drivers can release a frame in the derived object's destructor,
// independently of MediaBuffer's user data. Keep it until the last view.
static void TestCaptureOwner() {
  std::atomic<RK_U32> count{1};
  auto *frame = Handle(RK_MPI_MB_CreateBuffer(384, RK_FALSE, 0));
  frame->outstanding = &count;
  std::weak_ptr<MediaBuffer> original = frame->rkmedia_mb;
  MB_IMAGE_INFO_S info = {16, 16, 16, 16, IMAGE_TYPE_NV12};
  CHECK(RK_MPI_MB_ConvertToImgBuffer(frame, &info) == frame);
  CHECK(!original.expired());
  auto *view = Handle(RK_MPI_MB_Copy(frame, RK_TRUE));
  CHECK(!RK_MPI_MB_ReleaseBuffer(frame));
  CHECK(count.load() == 0 && !original.expired());
  CHECK(!RK_MPI_MB_ReleaseBuffer(view));
  CHECK(count.load() == 0 && original.expired());

  auto *output = Handle(RK_MPI_MB_CreateBuffer(32, RK_FALSE, 0));
  count = 1;
  output->outstanding = &count;
  auto downstream = output->rkmedia_mb;
  CHECK(!RK_MPI_MB_SetTimestamp(output, 17));
  CHECK(!RK_MPI_MB_SetSize(output, 12));
  CHECK(!downstream->GetUSTimeStamp() && !downstream->GetValidSize());
  CHECK(!RK_MPI_MB_ReleaseBuffer(output) && !count.load());
}

static void TestFlags() {
  CHECK(RK_MPI_MB_GetFlag(nullptr) == -RK_ERR_SYS_ILLEGAL_PARAM);
  CHECK(RK_MPI_MB_GetTsvcLevel(nullptr) == -RK_ERR_SYS_ILLEGAL_PARAM);
  CHECK(RK_MPI_MB_IsViFrame(nullptr) == RK_FALSE);
  CHECK(RK_MPI_MB_TsNodeDump(nullptr) == -RK_ERR_SYS_ILLEGAL_PARAM);
  auto *mb = Handle(RK_MPI_MB_CreateBuffer(64, RK_FALSE, 0));
  CHECK(!RK_MPI_MB_GetFlag(mb) && !RK_MPI_MB_GetTsvcLevel(mb));
  CHECK(!RK_MPI_MB_IsViFrame(mb));

  // Mirror the output callback's flag and temporal layer combinations.
  for (auto codec : {MB_TYPE_H264, MB_TYPE_H265}) {
    mb->type = codec;
    mb->flag = VENC_NALU_IDRSLICE;
    mb->tsvc_level = 0;
    CHECK(RK_MPI_MB_GetFlag(mb) == VENC_NALU_IDRSLICE);
    CHECK(!RK_MPI_MB_IsViFrame(mb));
    mb->flag = VENC_NALU_PSLICE;
    CHECK(RK_MPI_MB_IsViFrame(mb));
    mb->tsvc_level = 2;
    auto copy = RK_MPI_MB_Copy(mb, RK_TRUE);
    CHECK(RK_MPI_MB_GetFlag(copy) == VENC_NALU_PSLICE);
    CHECK(RK_MPI_MB_GetTsvcLevel(copy) == 2);
    CHECK(!RK_MPI_MB_IsViFrame(copy));
    CHECK(!RK_MPI_MB_ReleaseBuffer(copy));
  }
  mb->type = MB_TYPE_JPEG;
  mb->tsvc_level = 0;
  CHECK(!RK_MPI_MB_IsViFrame(mb));
#ifdef RKMEDIA_TIMESTAMP_DEBUG
  mb->rkmedia_mb->TimeStampRecord("min", INT64_MIN);
  mb->rkmedia_mb->TimeStampRecord("max", INT64_MAX);
  CHECK(!RK_MPI_MB_TsNodeDump(mb));
  mb->rkmedia_mb->TimeStampReset();
  CHECK(!RK_MPI_MB_TsNodeDump(mb));
#else
  CHECK(RK_MPI_MB_TsNodeDump(mb) == -RK_ERR_SYS_NOT_SUPPORT);
#endif
  CHECK(!RK_MPI_MB_ReleaseBuffer(mb));
}

static void TestPoolClose() {
  BufferPool cpp(2, 128, MediaBuffer::MemType::MEM_COMMON);
  auto lease = cpp.GetBuffer(true);
  CHECK(lease && cpp.IsValid());
  cpp.Close();
  cpp.Close();
  CHECK(!cpp.IsValid() && !cpp.GetBuffer(true));
  CHECK(lease->GetPtr() && lease->GetSize() == 128);
  MB_POOL_PARAM_S params = {};
  params.enMediaType = MB_TYPE_AUDIO;
  params.u32Cnt = 1;
  params.u32Size = 128;
  auto pool = RK_MPI_MB_POOL_Create(&params);
  CHECK(pool);
  auto *held = Handle(RK_MPI_MB_POOL_GetBuffer(pool, RK_TRUE));
  memset(held->ptr, 0x54, 128);
  std::atomic<int> ready{0};
  std::vector<std::thread> waiters;
  for (int i = 0; i < 8; ++i)
    waiters.emplace_back([&] {
      ++ready;
      CHECK(!RK_MPI_MB_POOL_GetBuffer(pool, RK_TRUE));
    });
  while (ready.load() != 8)
    std::this_thread::yield();
  CHECK(!RK_MPI_MB_POOL_Destroy(pool));
  for (auto &waiter : waiters)
    waiter.join();
  CHECK(static_cast<unsigned char *>(held->ptr)[127] == 0x54);
  CHECK(!RK_MPI_MB_ReleaseBuffer(held));
  CHECK(!RK_MPI_MB_POOL_GetBuffer(nullptr, RK_TRUE));
  CHECK(RK_MPI_MB_POOL_Destroy(nullptr) == -RK_ERR_SYS_ILLEGAL_PARAM);
  params.u32Cnt = UINT_MAX;
  CHECK(!RK_MPI_MB_POOL_Create(&params));
  params.u32Cnt = 1;
  params.enMediaType = static_cast<MB_TYPE_E>(17);
  CHECK(!RK_MPI_MB_POOL_Create(&params));
}

static void TestDmaSync() {
  CHECK(RK_MPI_MB_BeginCPUAccess(nullptr, RK_TRUE) == -RK_ERR_SYS_ILLEGAL_PARAM);
  CHECK(RK_MPI_MB_EndCPUAccess(nullptr, RK_FALSE) == -RK_ERR_SYS_ILLEGAL_PARAM);
  auto *mb = Handle(RK_MPI_MB_CreateBuffer(32, RK_FALSE, 0));
  CHECK(!RK_MPI_MB_BeginCPUAccess(mb, RK_TRUE));
  CHECK(!RK_MPI_MB_EndCPUAccess(mb, RK_TRUE));
  int pipes[2];
#ifdef _WIN32
  CHECK(!_pipe(pipes, 4096, _O_BINARY | _O_NOINHERIT));
#else
  CHECK(!pipe(pipes));
#endif
  mb->rkmedia_mb->SetFD(pipes[0]);
  CHECK(RK_MPI_MB_BeginCPUAccess(mb, RK_TRUE) < 0);
  CHECK(RK_MPI_MB_EndCPUAccess(mb, RK_FALSE) < 0);
  CHECK(!RK_MPI_MB_SetSize(mb, 32));
  CHECK(!MediaBuffer::Clone(*mb->rkmedia_mb));
#ifdef _WIN32
  CHECK(!_close(pipes[0]) && !_close(pipes[1]));
#else
  CHECK(!close(pipes[0]) && !close(pipes[1]));
#endif
  CHECK(!RK_MPI_MB_ReleaseBuffer(mb));
}

static void TestBounds() {
  MediaBuffer mb = MediaBuffer::Alloc2(64);
  CHECK(!MediaBuffer::Alloc2(0).GetPtr());
  mb.SetPtrArray(mb.GetPtr(), NUM_DATA_POINTERS - 1);
  mb.SetPtrArray(mb.GetPtr(), NUM_DATA_POINTERS);
  CHECK(mb.GetSize() == 64 && !mb.GetPtrArray(NUM_DATA_POINTERS));
  CHECK(!mb.GetPtrArray(SIZE_MAX));
  CHECK(mb.GetPtrArray(NUM_DATA_POINTERS - 1) == mb.GetPtr());
  auto *data = static_cast<unsigned char *>(mb.GetPtr());
  memset(data, 0x31, 64);
  mb.SetPtrArray(data + 1, 0);
  mb.SetPtrArray(data + 32, 1);
  mb.SetValidSize(32);
  auto clone = MediaBuffer::Clone(mb);
  CHECK(clone && clone->GetPtrArray(0) ==
                     static_cast<unsigned char *>(clone->GetPtr()) + 1);
  CHECK(!clone->GetPtrArray(1));
  mb.SetTimeVal({42, 500});
  CHECK(mb.GetUSTimeStamp() == 42000500);
  mb.SetAtomicTimeVal({-3, 250000});
  CHECK(mb.GetAtomicClock() == -2750000);
  using Seconds = decltype(timeval::tv_sec);
  if (sizeof(Seconds) == 8) {
    mb.SetTimeVal({static_cast<Seconds>(INT64_MAX / 1000000), 999999});
    mb.SetAtomicTimeVal({static_cast<Seconds>(INT64_MIN), 0});
    CHECK(mb.GetUSTimeStamp() == 42000500 && mb.GetAtomicClock() == -2750000);
  } else {
    mb.SetTimeVal({INT32_MAX, 999999});
    mb.SetAtomicTimeVal({INT32_MIN, 0});
    CHECK(mb.GetUSTimeStamp() == INT32_MAX * 1000000LL + 999999);
    CHECK(mb.GetAtomicClock() == INT32_MIN * 1000000LL);
  }
  SampleInfo info = {SAMPLE_FMT_S16, 2, 48000, 0};
  SampleBuffer samples(mb, info);
  samples.SetSamples(16);
  CHECK(samples.GetValidSize() == 64);
  for (int n : {-1, 0, 17, INT_MAX}) {
    samples.SetSamples(n);
    CHECK(!samples.GetValidSize() && !samples.GetSamples());
  }
  ImageBuffer image(mb, {PIX_FMT_NV12, 8, 8, 8, 8});
  CHECK(!image.IsValid());
  MB_IMAGE_INFO_S odd = {3, 3, 4, 3, IMAGE_TYPE_NV12};
  CHECK(!RK_MPI_MB_CreateImageBuffer(&odd, RK_FALSE, 0));
  odd.u32VerStride = 4;
  auto *padded = Handle(RK_MPI_MB_CreateImageBuffer(&odd, RK_FALSE, 0));
  odd.u32HorStride = 3;
  CHECK(!RK_MPI_MB_ConvertToImgBuffer(padded, &odd));
  CHECK(!RK_MPI_MB_ReleaseBuffer(padded));
}

int main() {
  TestViews();
  TestCaptureOwner();
  TestFlags();
  TestDmaSync();
  TestPoolClose();
  TestBounds();
}
