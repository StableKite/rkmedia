#include "../examples/common/ssd_files.h"
#include "check.h"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

static void check_invalid(const char *file) {
  char labels[NUM_CLASS][OBJ_NAME_MAX_SIZE];
  float priors[4][NUM_RESULTS];
  CHECK(loadLabelName(file, labels) < 0);
  CHECK(loadBoxPriors(file, priors) < 0);
}

int main(int argc, char **argv) {
  CHECK(argc == 3);
  char labels[NUM_CLASS][OBJ_NAME_MAX_SIZE];
  float priors[4][NUM_RESULTS];
  CHECK(!loadLabelName(argv[1], labels));
  CHECK(!strcmp(labels[1], "person"));
  CHECK(!loadBoxPriors(argv[2], priors));
  CHECK(priors[0][0] > 0 && priors[3][NUM_RESULTS - 1] > 0);

#ifdef _WIN32
  char path[64];
  snprintf(path, sizeof(path), "rkmedia-ssd-%d", _getpid());
  FILE *fp = fopen(path, "wbx");
  CHECK(fp && !fclose(fp));
#else
  char path[] = "/tmp/rkmedia-ssd-XXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0);
#endif
  int size;
  CHECK(!load_model(path, &size) && !size);
  check_invalid(path);
#ifdef _WIN32
  fp = fopen(path, "wb");
#else
  FILE *fp = fdopen(fd, "w");
#endif
  CHECK(fp);
  CHECK(fputs("one\r\ntwo\r\n", fp) >= 0 && !fclose(fp));
  check_invalid(path);
  unsigned char *model = load_model(path, &size);
  CHECK(model && size == 10 && !memcmp(model, "one\r\ntwo\r\n", 10));
  free(model);
  // Embedded NUL cannot turn an oversized label into a valid prefix.
  fp = fopen(path, "wb");
  CHECK(fp);
  for (int i = 0; i < NUM_CLASS; ++i)
    CHECK(fwrite("dog\0hidden\n", 1, 11, fp) == 11);
  CHECK(!fclose(fp));
  check_invalid(path);
  fp = fopen(path, "w");
  CHECK(fp);
  for (int i = 0; i < NUM_CLASS; ++i)
    CHECK(fputs("abcdefghijklmnop\r\n", fp) >= 0);
  CHECK(!fclose(fp));
  check_invalid(path);

  fp = fopen(path, "w");
  CHECK(fp);
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < NUM_RESULTS + 1; ++j)
      CHECK(fputs("1 ", fp) >= 0);
    CHECK(fputs("\n", fp) >= 0);
  }
  CHECK(!fclose(fp));
  check_invalid(path);
  CHECK(!remove(path));
  CHECK(!load_model(path, &size) && !size);
  check_invalid(path);
  return 0;
}
