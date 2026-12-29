#ifndef RKMEDIA_STRESS_RSS_H
#define RKMEDIA_STRESS_RSS_H

#include <stdio.h>
#include <string.h>

static inline void PrintRss(const char *tag, int seq) {
  printf("==========[%s]:%d\n", tag, seq);
  FILE *status = fopen("/proc/self/status", "r");
  if (!status) {
    perror("/proc/self/status");
    return;
  }
  char line[256];
  while (fgets(line, sizeof(line), status)) {
    if (strstr(line, "RSS") || !strncmp(line, "Rss", 3))
      fputs(line, stdout);
  }
  fclose(status);
}
#endif
