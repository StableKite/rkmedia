// Small operating-system differences used by the portable media core.
#ifndef EASYMEDIA_PLATFORM_H_
#define EASYMEDIA_PLATFORM_H_

#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <strings.h>
#include <sys/prctl.h>
#endif

namespace easymedia {

inline bool EqualIgnoreCase(const char *a, const char *b) {
#ifdef _WIN32
  return _stricmp(a, b) == 0;
#else
  return strcasecmp(a, b) == 0;
#endif
}

inline bool LocalTime(time_t value, struct tm &result) {
#ifdef _WIN32
  return localtime_s(&result, &value) == 0;
#else
  return localtime_r(&value, &result) != nullptr;
#endif
}

inline void SetWorkerName(const char *name) {
#ifdef _WIN32
  (void)name;
#else
  prctl(PR_SET_NAME, name, 0, 0, 0);
#endif
}

} // namespace easymedia
#endif
