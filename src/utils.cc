// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "utils.h"
#include "parse_number.h"
#include "platform.h"
#include "log_level.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <atomic>
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <mutex>
#include <sstream>

#ifdef RKMEDIA_SUPPORT_MINILOG
#include "minilogger/log.h"
#endif
enum { LOG_METHOD_MINILOG, LOG_METHOD_PRINT };

int rkmedia_log_method = LOG_METHOD_PRINT;

#ifndef _WIN32
static bool WriteAll(int fd, const void *buffer, size_t size) {
  const char *ptr = static_cast<const char *>(buffer);
  while (size > 0) {
    const ssize_t written = write(fd, ptr, size);
    if (written > 0) {
      ptr += static_cast<size_t>(written);
      size -= static_cast<size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR)
      continue;
    return false;
  }
  return true;
}
#endif

_API short g_level_list[RK_ID_BUTT] = {
    LOG_LEVEL_INFO, // g_unknow_log_level
    LOG_LEVEL_INFO, // g_vb_log_level
    LOG_LEVEL_INFO, // g_sys_log_level
    LOG_LEVEL_INFO, // g_vdec_log_level
    LOG_LEVEL_INFO, // g_venc_log_level
    LOG_LEVEL_INFO, // g_h264e_log_level
    LOG_LEVEL_INFO, // g_jpege_log_level
    LOG_LEVEL_INFO, // g_h265e_log_level
    LOG_LEVEL_INFO, // g_vo_log_level
    LOG_LEVEL_INFO, // g_vi_log_level
    LOG_LEVEL_INFO, // g_vp_log_level
    LOG_LEVEL_INFO, // g_aio_log_level
    LOG_LEVEL_INFO, // g_ai_log_level
    LOG_LEVEL_INFO, // g_ao_log_level
    LOG_LEVEL_INFO, // g_aenc_log_level
    LOG_LEVEL_INFO, // g_adec_log_level
    LOG_LEVEL_INFO, // g_algo_md_log_level
    LOG_LEVEL_INFO, // g_algo_od_log_level
    LOG_LEVEL_INFO, // g_rga_log_level
    LOG_LEVEL_INFO, // g_vmix_log_level
    LOG_LEVEL_INFO, // g_muxer_log_level
};

_API const char *mod_tag_list[RK_ID_BUTT] = {
    "UNKNOW", "VB", "SYS", "VDEC", "VENC", "H264E", "JPEGE",
    "H265E", "VO", "VI", "VP", "AIO", "AI", "AO", "AENC",
    "ADEC", "ALGO_MD", "ALGO_OD", "RGA", "VMIX", "MUXER"};

#ifndef RKMEDIA_LOG_FILE_PATH
#ifdef _WIN32
#define RKMEDIA_LOG_FILE_PATH ""
#else
#define RKMEDIA_LOG_FILE_PATH "/tmp/loglevel"
#endif
#endif
#define LOG_FILE_PATH RKMEDIA_LOG_FILE_PATH
namespace {

bool ReadLogLevel(const char *path) {
  char text[64];
#ifdef _WIN32
  FILE *file = fopen(path, "rb");
  if (!file)
    return false;
  const size_t len = fread(text, 1, sizeof(text), file);
  const bool failed = ferror(file) != 0;
  if (fclose(file) || failed)
    return false;
#else
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return false;
  ssize_t len;
  do {
    len = read(fd, text, sizeof(text));
  } while (len < 0 && errno == EINTR);
  close(fd);
#endif
  if (len <= 0 || static_cast<size_t>(len) == sizeof(text))
    return false;
  text[len] = '\0';
  char *eq = strchr(text, '=');
  if (!eq)
    return false;
  *eq++ = '\0';
  int level;
  if (!easymedia::ParseInt(eq, level) || level < SHRT_MIN || level > SHRT_MAX)
    return false;
  const bool all = easymedia::EqualIgnoreCase(text, "all");
  for (int i = 0; i < RK_ID_BUTT; ++i) {
    if (all || easymedia::EqualIgnoreCase(text, mod_tag_list[i]))
      SetLogLevel(i, level);
  }
  return true;
}

#ifdef _WIN32
// Loading or unloading a Windows DLL must not wait for a worker holding
// the loader lock. Refresh at most ten times per second on log reads.
std::atomic<bool> monitoring{false};
#endif

// Linux uses a joinable inotify worker and a wake descriptor for shutdown.
class LogMonitor {
public:
  ~LogMonitor() { Stop(); }

  void Start() {
    std::lock_guard<std::mutex> guard(lock);
    if (running)
      return;
#ifdef RKMEDIA_SUPPORT_MINILOG
    auto method = getenv("RKMEDIA_LOG_METHOD");
    if (method && strstr(method, "MINILOG")) {
      __minilog_log_init("RKMEDIA", NULL, false, false, "RKMEDIA", "0.1");
      rkmedia_log_method = LOG_METHOD_MINILOG;
    } else {
      rkmedia_log_method = LOG_METHOD_PRINT;
    }
#endif
    const char *level = getenv("RKMEDIA_LOG_LEVEL");
    int initial = LOG_LEVEL_INFO;
    if (level && strstr(level, "ERROR"))
      initial = LOG_LEVEL_ERROR;
    else if (level && strstr(level, "WARN"))
      initial = LOG_LEVEL_WARN;
    else if (level && strstr(level, "DBG"))
      initial = LOG_LEVEL_DBG;
    for (int i = 0; i < RK_ID_BUTT; ++i)
      SetLogLevel(i, initial);
    const char *file = getenv("RKMEDIA_LOG_FILE");
    path = file && *file ? file : LOG_FILE_PATH;
#ifdef _WIN32
    // Monitoring is opt-in. Do not truncate an existing configuration.
    if (!path.empty()) {
      modified = {};
      next_check = 0;
      monitoring = true;
    }
#else
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC |
                                    O_NONBLOCK, 0644);
    if (fd < 0)
      return;
    char command[16];
    snprintf(command, sizeof(command), "all=%d", initial);
    bool wrote = WriteAll(fd, command, strlen(command) + 1);
    close(fd);
    if (!wrote)
      return;

    watch = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (watch < 0)
      return;
    if (inotify_add_watch(watch, path.c_str(), IN_CLOSE_WRITE) < 0) {
      CloseDescriptors();
      return;
    }
    wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake < 0 || pthread_create(&thread, nullptr, Run, this) != 0) {
      CloseDescriptors();
      return;
    }
#endif
    running = true;
  }

  void Stop() {
    std::lock_guard<std::mutex> guard(lock);
    if (!running)
      return;
#ifdef _WIN32
    monitoring = false;
#else
    const uint64_t signal = 1;
    WriteAll(wake, &signal, sizeof(signal));
    pthread_join(thread, nullptr);
    CloseDescriptors();
#endif
    running = false;
  }

#ifdef _WIN32
  void Refresh() {
    const auto now = GetTickCount64();
    if (now < next_check.load(std::memory_order_relaxed))
      return;
    std::unique_lock<std::mutex> guard(lock, std::try_to_lock);
    if (!guard.owns_lock() || !running || now < next_check)
      return;
    next_check = now + 100;
    WIN32_FILE_ATTRIBUTE_DATA attr;
    if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &attr) &&
        !(attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        CompareFileTime(&modified, &attr.ftLastWriteTime) != 0 &&
        ReadLogLevel(path.c_str()))
      modified = attr.ftLastWriteTime;
  }
#endif

private:
#ifdef _WIN32
  FILETIME modified{};
  std::atomic<ULONGLONG> next_check{0};
#else
  static void *Run(void *arg) {
    auto &state = *static_cast<LogMonitor *>(arg);
    struct pollfd fds[] = {{state.watch, POLLIN, 0}, {state.wake, POLLIN, 0}};
    for (;;) {
      if (poll(fds, 2, -1) < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (fds[1].revents || !(fds[0].revents & POLLIN))
        break;
      char events[4096];
      if (read(state.watch, events, sizeof(events)) < 0) {
        if (errno == EINTR || errno == EAGAIN)
          continue;
        break;
      }
      // A burst of writes only requires loading the most recent value.
      ReadLogLevel(state.path.c_str());
    }
    return nullptr;
  }

  void CloseDescriptors() {
    if (watch >= 0)
      close(watch);
    if (wake >= 0)
      close(wake);
    wake = watch = -1;
  }

  pthread_t thread{};
  int wake = -1;
  int watch = -1;
#endif
  std::mutex lock;
  std::string path;
  bool running = false;
};

LogMonitor &Monitor() {
  static LogMonitor monitor;
  return monitor;
}

} // namespace

#ifdef _WIN32
short rkmedia_read_log_level(short *level) {
  if (monitoring.load(std::memory_order_relaxed)) {
    const int saved_errno = errno;
    Monitor().Refresh();
    errno = saved_errno;
  }
  return _InterlockedCompareExchange16(level, 0, 0);
}
#endif

_API void LOG_INIT() { Monitor().Start(); }
_API void LOG_DEINIT() { Monitor().Stop(); }

namespace easymedia {

bool parse_media_param_map(const char *param,
                           std::map<std::string, std::string> &map) {
  if (!param)
    return false;

  std::string token;
  std::istringstream tokenStream(param);
  while (std::getline(tokenStream, token)) {
    std::string key, value;
    std::istringstream subTokenStream(token);
    if (std::getline(subTokenStream, key, '='))
      std::getline(subTokenStream, value);
    map[key] = value;
  }

  return true;
}

bool parse_media_param_list(const char *param, std::list<std::string> &list,
                            const char delim) {
  if (!param)
    return false;

  std::string token;
  std::istringstream tokenStream(param);
  while (std::getline(tokenStream, token, delim))
    list.push_back(token);

  return true;
}

int parse_media_param_match(
    const char *param, std::map<std::string, std::string> &map,
    std::list<std::pair<const std::string, std::string &>> &list) {
  if (!easymedia::parse_media_param_map(param, map))
    return 0;
  int match_num = 0;
  for (auto &key : list) {
    const std::string &req_key = key.first;
    for (auto &entry : map) {
      const std::string &entry_key = entry.first;
      if (req_key == entry_key) {
        key.second = entry.second;
        match_num++;
        break;
      }
    }
  }

  return match_num;
}

bool has_intersection(const char *str, const char *expect,
                      std::list<std::string> *expect_list) {
  if (!expect || !*expect)
    return true;
  if (!str)
    return false;
  if (!expect_list) {
    // Factories provide immutable newline-separated format strings. Compare
    // entire tokens directly without allocating or populating a shared list.
    while (*str) {
      const auto length = strcspn(str, ",");
      for (auto type = expect; *type;) {
        const auto size = strcspn(type, "\n");
        if (length == size && memcmp(type, str, size) == 0)
          return true;
        type += size;
        if (*type)
          ++type;
      }
      str += length;
      if (*str)
        ++str;
    }
    return false;
  }
  // Previously compiled plugins may still share a lazily populated list.
  std::list<std::string> request;
  if (!parse_media_param_list(str, request, ','))
    return false;
  static std::mutex cache_mutex;
  std::lock_guard<std::mutex> guard(cache_mutex);
  if (expect_list->empty() && !parse_media_param_list(expect, *expect_list))
    return false;
  for (auto &req : request) {
    if (std::find(expect_list->begin(), expect_list->end(), req) !=
        expect_list->end()) {
      return true;
    }
  }
  return false;
}

std::string get_media_value_by_key(const char *param, const char *key) {
  std::map<std::string, std::string> param_map;
  if (!parse_media_param_map(param, param_map))
    return std::string();
  return param_map[key];
}

bool string_start_withs(std::string const &fullString,
                        std::string const &starting) {
  if (fullString.length() >= starting.length()) {
    return (0 == fullString.find(starting));
  } else {
    return false;
  }
}

bool string_end_withs(std::string const &fullString,
                      std::string const &ending) {
  if (fullString.length() >= ending.length()) {
    return (0 == fullString.compare(fullString.length() - ending.length(),
                                    ending.length(), ending));
  } else {
    return false;
  }
}

// Older releases exported this helper in Release builds as well.
_API bool DumpToFile(std::string path, const char *ptr, size_t len) {
  if (!ptr && len)
    return false;
#ifdef _WIN32
  FILE *file = fopen(path.c_str(), "wb");
  if (!file)
    return false;
  const bool written = !len || fwrite(ptr, 1, len, file) == len;
  return fclose(file) == 0 && written;
#else
  int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_SYNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    RKMEDIA_LOGI("Fail to open %s\n", path.c_str());
    return false;
  }
  RKMEDIA_LOGD("dump to %s, size %zu\n", path.c_str(), len);
  bool written = WriteAll(fd, ptr, len);
  return close(fd) == 0 && written;
#endif
}


} // namespace easymedia
