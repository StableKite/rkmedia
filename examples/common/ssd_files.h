// File formats used by the SSD Inception v2 example.
#ifndef RKMEDIA_EXAMPLES_SSD_FILES_H
#define RKMEDIA_EXAMPLES_SSD_FILES_H

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OBJ_NAME_MAX_SIZE 16
#define NUM_RESULTS 1917
#define NUM_CLASS 91

static int ssd_read_line(char **line, size_t *capacity, FILE *fp) {
#ifndef _WIN32
  const ssize_t len = getline(line, capacity, fp);
  return len < 0 || memchr(*line, '\0', (size_t)len) ? -1 : 0;
#else
  size_t used = 0;
  for (;;) {
    const int c = fgetc(fp);
    if (c == EOF) {
      if (!used || ferror(fp))
        return -1;
      break;
    }
    if (!c)
      return -1;
    if (used + 1 >= *capacity) {
      if (*capacity > (size_t)-1 / 2)
        return -1;
      const size_t next = *capacity ? *capacity * 2 : 128;
      char *grown = (char *)realloc(*line, next);
      if (!grown)
        return -1;
      *line = grown;
      *capacity = next;
    }
    (*line)[used++] = (char)c;
    if (c == '\n')
      break;
  }
  (*line)[used] = '\0';
  return 0;
#endif
}

static int loadLabelName(const char *path, char names[][OBJ_NAME_MAX_SIZE]) {
  FILE *fp = fopen(path, "r");
  if (!fp)
    return -1;

  int status = -1;
  char *line = NULL;
  size_t capacity = 0;
  for (int i = 0; i < NUM_CLASS; ++i) {
    if (ssd_read_line(&line, &capacity, fp) < 0)
      goto done;
    size_t length = strcspn(line, "\r\n");
    if (length == 0 || length >= OBJ_NAME_MAX_SIZE)
      goto done;
    memset(names[i], 0, OBJ_NAME_MAX_SIZE);
    memcpy(names[i], line, length);
  }
  status = 0;
done:
  free(line);
  fclose(fp);
  return status;
}

static int loadBoxPriors(const char *path, float priors[][NUM_RESULTS]) {
  FILE *fp = fopen(path, "r");
  if (!fp)
    return -1;

  int status = -1;
  char *line = NULL;
  size_t capacity = 0;
  for (int i = 0; i < 4; ++i) {
    if (ssd_read_line(&line, &capacity, fp) < 0)
      goto done;
    char *start = line;
    for (int j = 0; j < NUM_RESULTS; ++j) {
      char *end;
      errno = 0;
      float value = strtof(start, &end);
      if (start == end || errno == ERANGE || !isfinite(value))
        goto done;
      priors[i][j] = value;
      start = end;
    }
    if (start[strspn(start, " \t\r\n")] != '\0')
      goto done;
  }
  status = 0;
done:
  free(line);
  fclose(fp);
  return status;
}

static unsigned char *load_model(const char *path, int *model_size) {
  *model_size = 0;
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return NULL;

  unsigned char *data = NULL;
  long length = -1;
  if (fseek(fp, 0, SEEK_END) == 0)
    length = ftell(fp);
  if (length > 0 && length <= INT_MAX && fseek(fp, 0, SEEK_SET) == 0) {
    data = malloc((size_t)length);
    if (data && fread(data, 1, (size_t)length, fp) != (size_t)length) {
      free(data);
      data = NULL;
    }
    if (data)
      *model_size = (int)length;
  }
  fclose(fp);
  return data;
}

#endif
