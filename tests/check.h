#pragma once

#include <stdio.h>
#include <stdlib.h>

// Keep checks active in Release, including expressions that run the API.
#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr);        \
      abort();                                                                 \
    }                                                                          \
  } while (0)
