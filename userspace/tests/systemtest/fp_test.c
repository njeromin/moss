#include "fp_test.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include "limits_test.h"

#define MILLISECOND 1000000ULL
#define WORKERS 4
#define ROUNDS 200
// How often each busy thread has to see that others ran.
#define SWITCHES 5

// In fp_registers.S.
void fp_fill(uint64_t seed);
bool fp_check(uint64_t seed);
uint64_t fp_collect(void);
uint64_t fp_divide(uint64_t a, uint64_t b);

static size_t cpu_count;
static uint32_t done;
static uint32_t workers[WORKERS];
static volatile bool failed;
// Which of the busy threads ran last.
static volatile size_t last_busy;
// How many of them have not seen enough switches yet.
static volatile size_t busy_count;

static bool pin(uint32_t task, size_t cpu) {
  struct cpu_set set = {0};
  cpu_set_add(&set, cpu);
  return sys_task_set_affinity(task, &set) == SYS_OK;
}

static uint64_t make_seed(size_t index, unsigned round) {
  return 0x9e3779b97f4a7c15ULL * (index * ROUNDS + round + 1);
}

static _Noreturn void finish(size_t index, bool succeeded) {
  if (!succeeded) {
    failed = true;
  }
  sys_notification_signal(done, 1ULL << index);
  sys_exit(0);
}

// Run threads until they finish, all on one CPU or anywhere.
static bool run_workers(void (*entry)(uintptr_t), bool share_cpu) {
  failed = false;
  last_busy = WORKERS;
  busy_count = WORKERS;
  for (size_t i = 0; i < WORKERS; ++i) {
    if (sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)entry, i, CAP_SLOT_ANY,
                        &workers[i]) != SYS_OK ||
        (share_cpu && !pin(workers[i], cpu_count - 1))) {
      return false;
    }
  }
  for (size_t i = 0; i < WORKERS; ++i) {
    if (sys_task_start(workers[i], 0) != SYS_OK) {
      return false;
    }
  }
  uint64_t waiting = (1ULL << WORKERS) - 1;
  while (waiting != 0) {
    uint64_t bits;
    if (sys_notification_wait(done, 5000 * MILLISECOND, &bits) != SYS_OK) {
      return false;
    }
    waiting &= ~bits;
  }
  for (size_t i = 0; i < WORKERS; ++i) {
    if (sys_cap_delete(workers[i]) != SYS_OK) {
      return false;
    }
  }
  return !failed;
}

// New threads must not see what others left behind.
static void start_clear(uintptr_t index) {
  bool clear = fp_collect() == 0;
  fp_fill(make_seed(index, 0));
  sys_yield();
  finish(index, clear && fp_check(make_seed(index, 0)));
}

// Only the timer switches these threads, until each has seen enough switches. They
// keep running until all have, so that none is left alone.
static void stay_busy(uintptr_t index) {
  uint64_t seed = make_seed(index, 0);
  fp_fill(seed);
  unsigned switches = 0;
  while (busy_count != 0 && !failed) {
    if (!fp_check(seed)) {
      finish(index, false);
    }
    if (last_busy != index) {
      last_busy = index;
      if (++switches == SWITCHES) {
        __atomic_fetch_sub(&busy_count, 1, __ATOMIC_RELAXED);
      }
      // Keep some values for several switches, and change others each time.
      if (index % 2 == 0) {
        seed = make_seed(index, switches % ROUNDS);
        fp_fill(seed);
      }
    }
  }
  finish(index, true);
}

static void yield_often(uintptr_t index) {
  for (unsigned round = 0; round < ROUNDS; ++round) {
    uint64_t seed = make_seed(index, round);
    fp_fill(seed);
    // The registers are saved the first time, and only loaded after that.
    for (int i = 0; i < 3; ++i) {
      sys_yield();
      if (!fp_check(seed)) {
        finish(index, false);
      }
    }
  }
  finish(index, true);
}

// Sleep, and wake up on another CPU if there is one.
static void sleep_and_move(uintptr_t index) {
  uint32_t never;
  if (sys_notification_create(CAP_SLOT_ANY, &never) != SYS_OK) {
    finish(index, false);
  }
  bool matches = true;
  for (unsigned round = 0; round < ROUNDS && matches; ++round) {
    uint64_t seed = make_seed(index, round);
    uint64_t bits;
    fp_fill(seed);
    matches = pin(workers[index], (index + round) % cpu_count) &&
              fp_check(seed) &&
              sys_notification_wait(never, MILLISECOND / 20, &bits) ==
                  SYS_ERR_TIMED_OUT &&
              fp_check(seed);
  }
  sys_cap_delete(never);
  finish(index, matches);
}

int fp_test(void) {
  size_t used_before = memory_used(CAP_SLOT_VSPACE);
  if (sys_cpu_info(CPU_INFO_COUNT, &cpu_count) != SYS_OK ||
      sys_notification_create(CAP_SLOT_ANY, &done) != SYS_OK) {
    return 1;
  }
  if (fp_collect() != 0) {
    return 2;
  }
  if (fp_divide(1000000, 7) != 142857) {
    return 3;
  }
  // This thread has to keep its registers too.
  uint64_t seed = make_seed(WORKERS, 0);
  fp_fill(seed);
  // The second time, the CPU was last used by threads which filled them.
  if (!run_workers(start_clear, true) || !run_workers(start_clear, true)) {
    return 4;
  }
  if (!run_workers(stay_busy, true)) {
    return 5;
  }
  if (!run_workers(yield_often, true) || !run_workers(yield_often, false)) {
    return 6;
  }
  if (!run_workers(sleep_and_move, false)) {
    return 7;
  }
  if (!fp_check(seed)) {
    return 8;
  }
  sys_cap_delete(done);
  return wait_memory_used(used_before) ? 0 : 9;
}
