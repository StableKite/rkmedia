#include "check.h"
#include "rkmedia_api.h"
#include "utils.h"

#include <atomic>
#include <climits>
#include <string>
#include <thread>
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif

static int Descriptors() {
#ifdef _WIN32
  DWORD count;
  CHECK(GetProcessHandleCount(GetCurrentProcess(), &count));
  return static_cast<int>(count);
#else
  DIR *d = opendir("/proc/self/fd");
  CHECK(d);
  int count = 0;
  while (readdir(d))
    ++count;
  closedir(d);
  return count;
#endif
}

static int Level(MOD_ID_E module) {
  LOG_LEVEL_CONF_S config{};
  config.enModId = module;
  CHECK(!RK_MPI_LOG_GetLevelConf(&config));
  CHECK(!strcmp(config.cModName, mod_tag_list[module]));
  return config.s32Level;
}

static void Write(const char *file, const char *command, MOD_ID_E module,
                  int level) {
#ifdef _WIN32
  FILE *fp = fopen(file, "wb");
  CHECK(fp && fputs(command, fp) >= 0 && !fclose(fp));
#else
  int fd = open(file, O_WRONLY | O_TRUNC | O_CLOEXEC);
  CHECK(fd >= 0);
  CHECK(write(fd, command, strlen(command)) == (ssize_t)strlen(command));
  CHECK(!close(fd));
#endif
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (Level(module) != level) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
}

int main() {
#ifdef _WIN32
  char file[64];
  snprintf(file, sizeof(file), "rkmedia-log-%d", _getpid());
  FILE *fp = fopen(file, "wbx");
  CHECK(fp && !fclose(fp));
  CHECK(!_putenv_s("RKMEDIA_LOG_FILE", file));
  CHECK(!_putenv_s("RKMEDIA_LOG_LEVEL", "WARN"));
  LOG_INIT();
  LOG_INIT();
#else
  char file[] = "/tmp/rkmedia-log-XXXXXX";
  const int initial = Descriptors();
  int fd = mkstemp(file);
  CHECK(fd >= 0);
  close(fd);
  CHECK(!setenv("RKMEDIA_LOG_FILE", file, 1));
  CHECK(!setenv("RKMEDIA_LOG_LEVEL", "WARN", 1));
  LOG_INIT();
  LOG_INIT();
  CHECK(Descriptors() == initial + 2);
#endif
  CHECK(Level(RK_ID_SYS) == LOG_LEVEL_WARN);
  Write(file, "vmix=3\n", RK_ID_VMIX, 3);
  Write(file, "muxer=0", RK_ID_MUXER, 0);
  Write(file, "all=2\n", RK_ID_MUXER, 2);
  CHECK(Level(RK_ID_VMIX) == 2);

  LOG_LEVEL_CONF_S cfg{};
  strcpy(cfg.cModName, "all");
  cfg.s32Level = INT_MAX;
  CHECK(RK_MPI_LOG_SetLevelConf(&cfg) == -RK_ERR_SYS_ILLEGAL_PARAM);
  cfg.s32Level = LOG_LEVEL_WARN;
  CHECK(!RK_MPI_LOG_SetLevelConf(&cfg));
#ifdef _WIN32
  // Polling an unchanged file must not overwrite an explicit API update.
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
#endif
  CHECK(Level(RK_ID_SYS) == 1 && Level(RK_ID_VENC) == 1);
  cfg.cModName[0] = 0;
  cfg.enModId = RK_ID_SYS;
  std::atomic<bool> stop{false};
  std::thread reader([&] {
    while (!stop) {
      int value = Level(RK_ID_SYS);
      CHECK(value >= 0 && value <= 2);
      RKMEDIA_LOGD("unreachable\n");
    }
  });
  for (int i = 0; i < 2000; ++i) {
    cfg.s32Level = i % 3;
    CHECK(!RK_MPI_LOG_SetLevelConf(&cfg));
  }
  Write(file, "sys=0", RK_ID_SYS, 0);
  stop = true;
  reader.join();
  LOG_DEINIT();
  LOG_DEINIT();
#ifdef _WIN32
  // Include any one-time initialization by the CRT in the baseline.
  const int initial = Descriptors();
#else
  CHECK(Descriptors() == initial);
#endif
  for (int i = 0; i < 8; ++i) {
    LOG_INIT();
    CHECK(Level(RK_ID_MUXER) == LOG_LEVEL_WARN);
    LOG_DEINIT();
  }
  CHECK(Descriptors() == initial);
  CHECK(!remove(file));
}
