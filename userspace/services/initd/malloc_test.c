#include "malloc_test.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>
#include "limits_test.h"

#define SECOND 1000000000ULL
#define THREADS 4
#define POINTERS 32
#define STEPS 1000
#define LARGE ((size_t)1 << 20)

static uint32_t done;
static volatile bool failed;

static bool holds(const uint8_t* data, size_t size, uint8_t value) {
  for (size_t i = 0; i < size; ++i) {
    if (data[i] != value) {
      return false;
    }
  }
  return true;
}

static void use_heap(uintptr_t index) {
  uint8_t* pointers[POINTERS] = {0};
  size_t sizes[POINTERS];
  unsigned state = (unsigned)index;
  for (unsigned step = 0; step < STEPS + POINTERS; ++step) {
    state = state * 1103515245 + 12345;
    // Free what is left at the end.
    size_t i = step < STEPS ? (state >> 16) % POINTERS : step - STEPS;
    uint8_t value = (uint8_t)(index * POINTERS + i + 1);
    if (pointers[i] != NULL && step < STEPS && step % 3 == 0) {
      size_t size = (state >> 8) % 1000;
      uint8_t* moved = realloc(pointers[i], size);
      if (moved == NULL ||
          !holds(moved, size < sizes[i] ? size : sizes[i], value)) {
        failed = true;
        break;
      }
      memset(moved, value, size);
      pointers[i] = moved;
      sizes[i] = size;
    } else if (pointers[i] != NULL) {
      failed = failed || !holds(pointers[i], sizes[i], value);
      free(pointers[i]);
      pointers[i] = NULL;
    } else if (step < STEPS) {
      sizes[i] = (state >> 8) % (step % 16 == 0 ? 40000 : 500);
      pointers[i] = calloc(sizes[i], 1);
      if (pointers[i] == NULL || !holds(pointers[i], sizes[i], 0)) {
        failed = true;
        break;
      }
      memset(pointers[i], value, sizes[i]);
    }
  }
  sys_notification_signal(done, 1ULL << index);
  sys_exit(0);
}

static bool test_threads(void) {
  if (sys_notification_create(CAP_SLOT_ANY, &done) != SYS_OK) {
    return false;
  }
  for (uintptr_t i = 0; i < THREADS; ++i) {
    uint32_t task;
    if (sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)use_heap, i, CAP_SLOT_ANY,
                        &task) != SYS_OK ||
        sys_task_start(task, 0) != SYS_OK || sys_cap_delete(task) != SYS_OK) {
      return false;
    }
  }
  uint64_t waiting = (1ULL << THREADS) - 1;
  while (waiting != 0) {
    uint64_t bits;
    if (sys_notification_wait(done, 10 * SECOND, &bits) != SYS_OK) {
      return false;
    }
    waiting &= ~bits;
  }
  return sys_cap_delete(done) == SYS_OK && !failed;
}

int malloc_test(void) {
  // Leaves an arena for the next ones.
  void* small = malloc(100);
  if (small == NULL) {
    return 1;
  }
  size_t used = memory_used(CAP_SLOT_VSPACE);
  uint8_t* large = calloc(LARGE, 1);
  if (large == NULL || !holds(large, LARGE, 0) ||
      memory_used(CAP_SLOT_VSPACE) < used + LARGE) {
    return 2;
  }
  memset(large, 1, LARGE);
  free(large);
  // Freeing it gave the memory back.
  if (!wait_memory_used(used)) {
    return 3;
  }
  if (malloc(SIZE_MAX / 2) != NULL || calloc(SIZE_MAX / 2, 4) != NULL) {
    return 4;
  }
  if (!test_threads()) {
    return 5;
  }
  // With nothing allocated, one arena is kept as before.
  free(small);
  return wait_memory_used(used) ? 0 : 6;
}
