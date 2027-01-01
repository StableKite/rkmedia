#include "buffer.h"
#include "control.h"
#include "flow.h"
#include "image.h"
#include "media_config.h"
#include "rga_filter.h"
#include "sound.h"

#include "check.h"

#include <future>
#include <thread>
#include <vector>

using namespace easymedia;

static void TestClock() {
  MediaBuffer b;
  for (int64_t us : {0LL, 1234567LL, -7654321LL, 2147483647999999LL,
                     -2147483648999999LL}) {
    b.SetUSTimeStamp(us);
    b.SetAtomicTimeVal(b.GetTimeVal());
    CHECK(b.GetAtomicClock() == us);
    b.SetUSTimeStamp(0);
    b.SetTimeVal(b.GetAtomicTimeVal());
    CHECK(b.GetUSTimeStamp() == us);
  }
  for (int64_t us : {INT64_MIN, INT64_MAX}) {
    b.SetAtomicClock(us);
    errno = 0;
    const auto value = b.GetAtomicTimeVal();
    if (sizeof(value.tv_sec) < 8) {
      CHECK(!value.tv_sec && !value.tv_usec && errno == EOVERFLOW);
    } else {
      b.SetTimeVal(value);
      CHECK(b.GetUSTimeStamp() == us);
    }
  }
  CHECK(easymedia::gettimeofday() > 0);
}

static void TestLock() {
  ReadWriteLockMutex lock;
  CHECK(lock.valid);
  lock.read_lock();
  auto reader = std::async(std::launch::async, [&] {
    lock.read_lock();
    lock.unlock();
  });
  CHECK(reader.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
  reader.get();
  lock.unlock();

  int value = 0;
  int inverse = ~value;
  std::vector<std::thread> threads;
  for (int i = 0; i < 6; ++i) {
    threads.emplace_back([&, i] {
      for (int n = 0; n < 1000; ++n) {
        if (i < 2) {
          AutoLockMutex guard(lock);
          ++value;
          inverse = ~value;
        } else {
          lock.read_lock();
          CHECK(value >= 0 && value <= 2000 && inverse == ~value);
          lock.unlock();
        }
      }
    });
  }
  for (auto &t : threads)
    t.join();
  CHECK(value == 2000 && inverse == ~value);
}

int main() {
  TestClock();
  TestLock();
}
