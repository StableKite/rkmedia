#include "../examples/common/ssd_files.h"
#include "check.h"

#include <unistd.h>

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

  char path[] = "/tmp/rkmedia-ssd-XXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0);
  int size;
  CHECK(!load_model(path, &size) && !size);
  check_invalid(path);
  FILE *fp = fdopen(fd, "w");
  CHECK(fp);
  CHECK(fputs("one\r\ntwo\r\n", fp) >= 0 && !fclose(fp));
  check_invalid(path);
  unsigned char *model = load_model(path, &size);
  CHECK(model && size == 10 && !memcmp(model, "one\r\ntwo\r\n", 10));
  free(model);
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
  CHECK(!unlink(path));
  CHECK(!load_model(path, &size) && !size);
  check_invalid(path);
  return 0;
}
