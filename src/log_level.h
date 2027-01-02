#pragma once

#include "utils.h"
#ifdef _WIN32
#include <intrin.h>
#endif

// Both the file monitor and the C API validate the level before storage.
static inline void SetLogLevel(int index, int level) {
#ifdef _WIN32
  _InterlockedExchange16(&g_level_list[index], static_cast<short>(level));
#else
  __atomic_store_n(&g_level_list[index], level, __ATOMIC_RELAXED);
#endif
}
