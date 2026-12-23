#pragma once

#include <stdio.h>
#include <stdlib.h>

// End the program unless the condition holds.
#define CHECK(condition)                                               \
  do {                                                                 \
    if (!(condition)) {                                                \
      printf("%s:%d: %s\n", __FILE_NAME__, __LINE__, #condition);      \
      exit(1);                                                         \
    }                                                                  \
  } while (0)

void test_threads(void);
