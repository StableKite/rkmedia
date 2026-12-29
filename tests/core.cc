#include "buffer.h"
#include "check.h"

#include <climits>
#include <thread>

using namespace easymedia;

static void TestFormats() {
  for (int i = 0; i < PIX_FMT_NB; ++i) {
    auto fmt = static_cast<PixelFormat>(i);
    CHECK(PixFmtToString(fmt));
    CHECK(StringToPixFmt(PixFmtToString(fmt)) == fmt);
    CHECK(CalPixFmtSize(fmt, 0, 64) == 0);
    CHECK(CalPixFmtSize(fmt, -1, 64) == 0);
    CHECK(CalPixFmtSize(fmt, INT_MAX, INT_MAX, 16) == 0);
  }
  CHECK(CalPixFmtSize(PIX_FMT_NV12, 1920, 1080) == 3110400);
  CHECK(CalPixFmtSize(PIX_FMT_NV12, 1920, 1080, 16) == 3133440);
  CHECK(CalPixFmtSize(PIX_FMT_FBC0, 17, 15) == 4096 + 768);
  CHECK(CalPixFmtSize(PIX_FMT_FBC2, 17, 15) == 4096 + 1024);
  CHECK(CalPixFmtSize(PIX_FMT_RGB888, 30000, 30000) == 0);
  CHECK(TwoImageRectToString({}).empty());
}

static void TestClone() {
  auto src = MediaBuffer::Alloc(64);
  CHECK(src && !src->GetAtomicClock() && !src->GetDbgInfoSize());
  for (int i = 0; i < NUM_DATA_POINTERS; ++i)
    CHECK(!src->GetPtrArray(i));
  src->SetValidSize(65);
  CHECK(!MediaBuffer::Clone(*src));
  memset(src->GetPtr(), 42, 64);
  src->SetValidSize(64);
  src->SetUSTimeStamp(77);
  src->SetAtomicClock(13);
  src->SetTsvcLevel(2);
  auto copy = MediaBuffer::Clone(*src);
  CHECK(copy && copy->GetPtr() != src->GetPtr());
  CHECK(!memcmp(copy->GetPtr(), src->GetPtr(), 64));
  CHECK(copy->GetAtomicClock() == 13 && copy->GetUSTimeStamp() == 77);
  CHECK(copy->GetTsvcLevel() == 2);
}

static void TestPool() {
  using Mem = MediaBuffer::MemType;
  BufferPool invalid(0, 64, Mem::MEM_COMMON);
  CHECK(!invalid.GetBuffer(true));
  std::shared_ptr<MediaBuffer> view;
  {
    BufferPool pool(1, 64, Mem::MEM_COMMON);
    auto mb = pool.GetBuffer();
    CHECK(mb && !pool.GetBuffer(false));
    view = std::make_shared<MediaBuffer>(*mb);
    mb.reset();
    CHECK(!pool.GetBuffer(false));
    memset(view->GetPtr(), 17, 64);
  }
  CHECK(static_cast<unsigned char *>(view->GetPtr())[63] == 17);
  view.reset();

  BufferPool pool(4, 256, Mem::MEM_COMMON);
  std::vector<std::thread> threads;
  for (int i = 1; i <= 8; ++i) {
    threads.emplace_back([&pool, i] {
      for (int k = 0; k < 2000; ++k) {
        auto mb = pool.GetBuffer();
        CHECK(mb && mb->GetSize() == 256);
        memset(mb->GetPtr(), i, 256);
        CHECK(static_cast<unsigned char *>(mb->GetPtr())[255] == i);
      }
    });
  }
  for (auto &worker : threads)
    worker.join();
  std::vector<std::shared_ptr<MediaBuffer>> held;
  for (int i = 0; i < 4; ++i) {
    held.push_back(pool.GetBuffer(false));
    CHECK(held.back());
  }
  CHECK(!pool.GetBuffer(false));
}

static void TestAudioFormats() {
  CHECK(StringToSampleFmt(nullptr) == SAMPLE_FMT_NONE);
  for (int i = 0; i < SAMPLE_FMT_NB; ++i) {
    const auto fmt = static_cast<SampleFormat>(i);
    CHECK(SampleFmtToString(fmt) &&
          StringToSampleFmt(SampleFmtToString(fmt)) == fmt);
    SampleInfo info = {fmt, 2, 44100, 0};
    CHECK(SampleInfoIsValid(info));
    CHECK(GetSampleSize(info) == 2 || GetSampleSize(info) == 4 ||
          GetSampleSize(info) == 8);
    info.channels = -1;
    CHECK(!SampleInfoIsValid(info) && !GetSampleSize(info));
  }
  CHECK(!SampleInfoIsValid({SAMPLE_FMT_NB, 2, 48000, 1024}));
  CHECK(!SampleInfoIsValid({SAMPLE_FMT_S16, 2, 48000, -1}));
}

int main() {
  TestAudioFormats();
  TestFormats();
  TestClone();
  TestPool();
}
