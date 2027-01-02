#pragma once

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <poll.h>
#endif

// Check readability without consuming the queue's notification.
static int WaitForPacket(int fd, int timeout_ms) {
#ifdef _WIN32
  const ULONGLONG start = GetTickCount64();
  HANDLE pipe = (HANDLE)_get_osfhandle(fd);
  do {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL))
      return -1;
    if (available)
      return 1;
    if (!timeout_ms)
      break;
    Sleep(1);
  } while (GetTickCount64() - start < (ULONGLONG)timeout_ms);
  return 0;
#else
  struct pollfd ready = {fd, POLLIN, 0};
  int result = poll(&ready, 1, timeout_ms);
  return result == 1 && !(ready.revents & POLLIN) ? -1 : result;
#endif
}
