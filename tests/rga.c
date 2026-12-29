#include "check.h"
#include "rkmedia_api.h"
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void *send_frames(void *buffer) {
  for (int i = 0; i < 8; ++i) {
    usleep(10000);
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, 0, buffer));
    MEDIA_BUFFER out = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, 0, 1000);
    CHECK(out && !RK_MPI_MB_ReleaseBuffer(out));
  }
  return NULL;
}

static void test_luma(MEDIA_BUFFER src) {
  RECT_S rect = {16, 8, 32, 32};
  VIDEO_REGION_INFO_S regions = {1, &rect};
  RK_U64 sum = 0;
  CHECK(RK_MPI_RGA_GetChnRegionLuma(0, &regions, &sum, 5) != 0);
  CHECK(!RK_MPI_MB_BeginCPUAccess(src, RK_FALSE));
  memset(RK_MPI_MB_GetPtr(src), 230, 128 * 64);
  CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_FALSE));
  pthread_t sender;
  CHECK(!pthread_create(&sender, NULL, send_frames, src));
  CHECK(!RK_MPI_RGA_GetChnRegionLuma(0, &regions, &sum, 1000));
  CHECK(sum == 230 * 32 * 32);
  CHECK(!pthread_join(sender, NULL));
}

static void round_trip(IMAGE_TYPE_E fmt, unsigned bytes) {
  RGA_ATTR_S attr = {0};
  attr.stImgIn = (RGA_INFO_S){fmt, 0, 0, 128, 64, 128, 64};
  attr.stImgOut = attr.stImgIn;
  attr.bEnBufPool = RK_TRUE;
  attr.u16BufPoolCnt = 3;
  CHECK(!RK_MPI_RGA_CreateChn(0, &attr));
  CHECK(!RK_MPI_SYS_SetMediaBufferDepth(RK_ID_RGA, 0, 1));
  CHECK(!RK_MPI_SYS_StartGetMediaBuffer(RK_ID_RGA, 0));
  MB_IMAGE_INFO_S info = {128, 64, 128, 64, fmt};
  MEDIA_BUFFER src = RK_MPI_MB_CreateImageBuffer(&info, RK_TRUE, 0);
  CHECK(src && RK_MPI_MB_GetFD(src) >= 0);
  CHECK(!RK_MPI_MB_SetSize(src, bytes));
  MEDIA_BUFFER held = NULL;
  for (int i = 0; i < 32; ++i) {
    CHECK(!RK_MPI_MB_BeginCPUAccess(src, RK_FALSE));
    unsigned char *data = RK_MPI_MB_GetPtr(src);
    for (unsigned j = 0; j < bytes; ++j)
      data[j] = (unsigned char)(j * 73 + i * 19);
    CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_FALSE));
    CHECK(!RK_MPI_MB_SetTimestamp(src, 1000 + i));
    CHECK(!RK_MPI_SYS_SendMediaBuffer(RK_ID_RGA, 0, src));
    MEDIA_BUFFER dst = RK_MPI_SYS_GetMediaBuffer(RK_ID_RGA, 0, 2000);
    CHECK(dst && RK_MPI_MB_GetFD(dst) >= 0);
    CHECK(RK_MPI_MB_GetTimestamp(dst) == (RK_U64)(1000 + i));
    CHECK(RK_MPI_MB_GetSize(dst) == bytes);
    CHECK(!RK_MPI_MB_BeginCPUAccess(src, RK_TRUE));
    CHECK(!RK_MPI_MB_BeginCPUAccess(dst, RK_TRUE));
    CHECK(!memcmp(data, RK_MPI_MB_GetPtr(dst), bytes));
    CHECK(!RK_MPI_MB_EndCPUAccess(dst, RK_TRUE));
    CHECK(!RK_MPI_MB_EndCPUAccess(src, RK_TRUE));
    if (i == 31)
      held = RK_MPI_MB_Copy(dst, RK_TRUE);
    CHECK(!RK_MPI_MB_ReleaseBuffer(dst));
  }
  if (fmt == IMAGE_TYPE_NV12)
    test_luma(src);
  CHECK(!RK_MPI_RGA_DestroyChn(0));
  CHECK(held && !RK_MPI_MB_BeginCPUAccess(held, RK_TRUE));
  CHECK(*(unsigned char *)RK_MPI_MB_GetPtr(held) == (unsigned char)(31 * 19));
  CHECK(!RK_MPI_MB_EndCPUAccess(held, RK_TRUE));
  CHECK(!RK_MPI_MB_ReleaseBuffer(held));
  CHECK(!RK_MPI_MB_ReleaseBuffer(src));
}

static double monotonic_seconds(void) {
  struct timespec ts;
  CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void report(FILE *log, double elapsed, unsigned long cycles) {
  DIR *fds = opendir("/proc/self/fd");
  CHECK(fds);
  unsigned count = 0;
  struct dirent *entry;
  while ((entry = readdir(fds)))
    if (entry->d_name[0] != '.' && atoi(entry->d_name) != dirfd(fds))
      ++count;
  CHECK(!closedir(fds));

  FILE *status = fopen("/proc/self/status", "r");
  CHECK(status);
  char line[256];
  unsigned long rss = 0;
  while (fgets(line, sizeof(line), status))
    if (sscanf(line, "VmRSS: %lu", &rss) == 1)
      break;
  CHECK(!fclose(status) && rss);
  CHECK(fprintf(log, "%.3f,%lu,%llu,%u,%lu\n", elapsed, cycles,
                64ULL * cycles, count, rss) > 0);
  CHECK(!fflush(log));
}

int main(int argc, char **argv) {
  FILE *log = NULL;
  long seconds = 0;
  if (argc != 1) {
    if (argc != 3) {
      fprintf(stderr, "usage: %s [seconds new-log.csv]\n", argv[0]);
      return EXIT_FAILURE;
    }
    errno = 0;
    char *end;
    seconds = strtol(argv[1], &end, 10);
    if (errno || *end || seconds <= 0)
      return EXIT_FAILURE;
    log = fopen(argv[2], "wx");
    if (!log) {
      perror(argv[2]);
      return EXIT_FAILURE;
    }
    CHECK(fputs("elapsed_s,cycles,compared_frames,open_fds,rss_kib\n", log) >= 0);
  }
  CHECK(!RK_MPI_SYS_Init());
  const double start = monotonic_seconds();
  double elapsed, next_report = 0;
  unsigned long cycles = 0;
  do {
    if (log)
      alarm(90);
    round_trip(IMAGE_TYPE_NV12, 128 * 64 * 3 / 2);
    round_trip(IMAGE_TYPE_RGB888, 128 * 64 * 3);
    ++cycles;
    elapsed = monotonic_seconds() - start;
    if (log && (elapsed >= next_report || elapsed >= seconds)) {
      report(log, elapsed, cycles);
      next_report = elapsed + 60;
    }
  } while (elapsed < seconds);
  if (log) {
    alarm(0);
    CHECK(!fclose(log));
  }
  printf("RGA: %lu cycles, %llu NV12 and RGB888 frames matched in %.3f s\n",
         cycles, 64ULL * cycles, elapsed);
  return 0;
}
