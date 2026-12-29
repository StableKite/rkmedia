#include "buffer.h"
#include "flow.h"
#ifdef RKMEDIA_TEST_RGA_LAYOUT
#include "rga_filter.h"
#endif
#include <cstdio>
#include <cstring>

using namespace easymedia;
struct Layout : public Flow {
  static void print() {
#define SIZE(T) printf("%-28s size=%zu align=%zu\n", #T, sizeof(T), alignof(T))
    SIZE(LockMutex);
    SIZE(ConditionLockMutex);
    SIZE(ReadWriteLockMutex);
    SIZE(Flow);
    SIZE(Flow::FlowMap);
    SIZE(Flow::Input);
    SIZE(SlotMap);
    SIZE(MediaBuffer);
    SIZE(ImageBuffer);
    SIZE(SampleBuffer);
    SIZE(MediaGroupBuffer);
    SIZE(BufferPool);
    SIZE(Layout);
#ifdef RKMEDIA_TEST_RGA_LAYOUT
    SIZE(RgaFilter);
#endif
#undef SIZE
  }
  unsigned char sentinel[10];
};

int main() {
  Layout::print();
  Layout flow;
  memset(flow.sentinel, 0x47, sizeof(flow.sentinel));
  if (flow.SetInputFpsControl(30, 20) != 0 || flow.SetRunTimes(3) != 3 ||
      flow.GetRunTimesRemaining() != 3)
    return 1;
  for (auto v : flow.sentinel)
    if (v != 0x47)
      return 2;
  BufferPool pools[2] = {{1, 128, MediaBuffer::MemType::MEM_COMMON},
                         {1, 512, MediaBuffer::MemType::MEM_COMMON}};
  auto a = pools[0].GetBuffer(false);
  auto b = pools[1].GetBuffer(false);
  if (!a || !b || a->GetSize() != 128 || b->GetSize() != 512 ||
      pools[0].GetBuffer(false) || pools[1].GetBuffer(false))
    return 3;
  flow.SetOutputCallBack(nullptr, nullptr);
  flow.SetDisable();
  puts("PASS");
}
