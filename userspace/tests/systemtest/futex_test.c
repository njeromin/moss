#include "futex_test.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include "limits_test.h"

#define MILLISECOND 1000000ULL
#define SECOND (1000 * MILLISECOND)
#define WORKERS 4
#define HANDOVERS 2000
#define INCREMENTS 2000
// Words this far apart use the same queue in the kernel.
#define SAME_QUEUE 16

static size_t cpu_count;
static uint32_t workers[WORKERS];
static _Alignas(64) uint32_t words[2 * SAME_QUEUE];
static uint32_t running;
static uint32_t woken;
static bool failed;
static uint32_t mutex;
static volatile unsigned counter;  // Protected by the mutex.

static uint32_t load(const uint32_t* word) {
  return __atomic_load_n(word, __ATOMIC_ACQUIRE);
}

static bool pin(uint32_t task, size_t cpu) {
  struct cpu_set set = {0};
  cpu_set_add(&set, cpu);
  return sys_task_set_affinity(task, &set) == SYS_OK;
}

static uint64_t now(void) {
  uint64_t time = 0;
  sys_clock_get(&time);
  return time;
}

static uint64_t read_counter(void) {
  uint64_t ticks;
  __asm__ volatile("rdtime %0" : "=r"(ticks));
  return ticks;
}

// The counter and the clock have to advance alike, given the frequency.
static bool frequency_is_right(void) {
  uint64_t frequency = 0;
  if (sys_clock_frequency(&frequency) != SYS_OK || frequency == 0) {
    return false;
  }
  uint32_t never = 0;
  uint64_t first = read_counter();
  uint64_t start = now();
  uint64_t second = read_counter();
  if (sys_futex_wait(&never, 0, 20 * MILLISECOND) != SYS_ERR_TIMED_OUT) {
    return false;
  }
  uint64_t third = read_counter();
  uint64_t end = now();
  uint64_t fourth = read_counter();
  // The clock was read between these, however long that took.
  uint64_t tick = SECOND / frequency + 1;
  uint64_t least = (third - second) * SECOND / frequency;
  uint64_t most = (fourth - first) * SECOND / frequency;
  uint64_t passed = end - start;
  return passed + tick >= least && passed <= most + tick;
}

static _Noreturn void finish(bool succeeded) {
  if (!succeeded) {
    __atomic_store_n(&failed, true, __ATOMIC_RELEASE);
  }
  if (__atomic_sub_fetch(&running, 1, __ATOMIC_RELEASE) == 0) {
    sys_futex_wake(&running, 1, NULL);
  }
  sys_exit(0);
}

static bool start_workers(void (*entry)(uintptr_t), size_t count,
                          bool share_cpu) {
  running = (uint32_t)count;
  failed = false;
  for (size_t i = 0; i < count; ++i) {
    if (sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)entry, i, CAP_SLOT_ANY,
                        &workers[i]) != SYS_OK ||
        !pin(workers[i], share_cpu ? 0 : i % cpu_count) ||
        sys_task_start(workers[i], 0) != SYS_OK) {
      return false;
    }
  }
  return true;
}

static bool join_workers(size_t count) {
  uint32_t left;
  while ((left = load(&running)) != 0) {
    if (sys_futex_wait(&running, left, 5 * SECOND) == SYS_ERR_TIMED_OUT) {
      return false;
    }
  }
  for (size_t i = 0; i < count; ++i) {
    if (sys_cap_delete(workers[i]) != SYS_OK) {
      return false;
    }
  }
  return !__atomic_load_n(&failed, __ATOMIC_ACQUIRE);
}

static int test_clock(void) {
  uint64_t before = now();
  if (before == 0) {
    return 1;
  }
  // All CPUs agree on the time.
  for (size_t i = 0; i < 4 * cpu_count; ++i) {
    uint64_t after;
    if (!pin(CAP_SLOT_TASK, i % cpu_count) || (after = now()) < before) {
      return 2;
    }
    before = after;
  }
  sys_task_set_affinity(CAP_SLOT_TASK, NULL);
  // Timeouts use the same time.
  if (!frequency_is_right()) {
    return 15;
  }
  before = now();
  if (sys_futex_wait(&words[0], 0, 5 * MILLISECOND) != SYS_ERR_TIMED_OUT) {
    return 3;
  }
  uint64_t taken = now() - before;
  return taken >= 5 * MILLISECOND && taken < SECOND ? 0 : 4;
}

static int test_arguments(void) {
  size_t count = 1;
  uint32_t* misaligned = (uint32_t*)((uintptr_t)words + 2);
  uint32_t* unmapped = (uint32_t*)16;
  uint32_t* in_kernel = (uint32_t*)0xffffffff80200000;
  if (sys_futex_wait(misaligned, 0, 0) != SYS_ERR_INVALID_ARG ||
      sys_futex_wait(unmapped, 0, 0) != SYS_ERR_INVALID_ARG ||
      sys_futex_wait(in_kernel, 0, 0) != SYS_ERR_INVALID_ARG ||
      sys_futex_wake(misaligned, 1, NULL) != SYS_ERR_INVALID_ARG ||
      sys_futex_wake(in_kernel, 1, NULL) != SYS_ERR_INVALID_ARG) {
    return 5;
  }
  words[0] = 0x80000001;
  if (sys_futex_wait(&words[0], 1, TIMEOUT_FOREVER) != SYS_ERR_WOULD_BLOCK ||
      sys_futex_wait(&words[0], 0x80000001, 0) != SYS_ERR_TIMED_OUT ||
      sys_futex_wake(&words[0], FUTEX_WAKE_ALL, &count) != SYS_OK ||
      count != 0) {
    return 6;
  }
  words[0] = 0;
  return 0;
}

// The last one waits for another word.
static void wait_once(uintptr_t index) {
  uint32_t* word = &words[index == WORKERS - 1 ? SAME_QUEUE : 0];
  bool succeeded = sys_futex_wait(word, 0, 5 * SECOND) == SYS_OK;
  __atomic_fetch_add(&woken, 1, __ATOMIC_RELEASE);
  finish(succeeded);
}

// Wake exactly this many, once they are asleep.
static bool wake(size_t word, size_t max, uint32_t expected) {
  uint32_t total = 0;
  uint64_t deadline = now() + 2 * SECOND;
  while (total < expected && now() < deadline) {
    size_t count;
    if (sys_futex_wake(&words[word], max, &count) != SYS_OK || count > max) {
      return false;
    }
    total += (uint32_t)count;
    sys_yield();
  }
  return total == expected;
}

static int test_waking(void) {
  woken = 0;
  if (!start_workers(wait_once, WORKERS, false)) {
    return 7;
  }
  size_t count;
  if (!wake(0, 1, 1) || !wake(0, FUTEX_WAKE_ALL, WORKERS - 2) ||
      sys_futex_wake(&words[0], FUTEX_WAKE_ALL, &count) != SYS_OK ||
      count != 0) {
    return 8;
  }
  // They all run, which can take a while if the host is busy.
  uint64_t deadline = now() + 2 * SECOND;
  while (load(&woken) < WORKERS - 1 && now() < deadline) {
    sys_yield();
  }
  // The other one, which shares their queue, is still asleep.
  sys_futex_wait(&words[1], 0, 2 * MILLISECOND);
  if (load(&woken) != WORKERS - 1 || !wake(SAME_QUEUE, 1, 1)) {
    return 9;
  }
  return join_workers(WORKERS) ? 0 : 10;
}

// Each waits for its turn and then lets the next one run. If any wakeup is missed,
// all of them get stuck.
static void take_turns(uintptr_t index) {
  for (uint32_t turn = (uint32_t)index; turn < HANDOVERS; turn += WORKERS) {
    uint32_t current;
    while ((current = load(&words[0])) != turn) {
      if (sys_futex_wait(&words[0], current, 2 * SECOND) == SYS_ERR_TIMED_OUT) {
        finish(false);
      }
    }
    __atomic_store_n(&words[0], turn + 1, __ATOMIC_RELEASE);
    sys_futex_wake(&words[0], FUTEX_WAKE_ALL, NULL);
  }
  finish(true);
}

// Zero is unlocked, one is locked, and two is locked with others waiting.
static bool lock(void) {
  uint32_t state = 0;
  if (__atomic_compare_exchange_n(&mutex, &state, 1, false, __ATOMIC_ACQUIRE,
                                  __ATOMIC_RELAXED)) {
    return true;
  }
  while (__atomic_exchange_n(&mutex, 2, __ATOMIC_ACQUIRE) != 0) {
    if (sys_futex_wait(&mutex, 2, 2 * SECOND) == SYS_ERR_TIMED_OUT) {
      return false;
    }
  }
  return true;
}

static void unlock(void) {
  if (__atomic_exchange_n(&mutex, 0, __ATOMIC_RELEASE) == 2) {
    sys_futex_wake(&mutex, 1, NULL);
  }
}

static void increment(uintptr_t index) {
  for (unsigned i = 0; i < INCREMENTS; ++i) {
    if (!lock()) {
      finish(false);
    }
    unsigned value = counter;
    if ((i + index) % 64 == 0) {
      sys_yield();  // Make the others wait.
    }
    counter = value + 1;
    unlock();
  }
  finish(true);
}

static int test_contention(void) {
  for (int share_cpu = 0; share_cpu < 2; ++share_cpu) {
    words[0] = 0;
    if (!start_workers(take_turns, WORKERS, share_cpu) ||
        !join_workers(WORKERS) || words[0] != HANDOVERS) {
      return 11;
    }
    counter = 0;
    if (!start_workers(increment, WORKERS, share_cpu) ||
        !join_workers(WORKERS) || counter != WORKERS * INCREMENTS) {
      return 12;
    }
  }
  words[0] = 0;
  return 0;
}

int futex_test(void) {
  size_t used_before = memory_used(CAP_SLOT_VSPACE);
  if (sys_cpu_info(CPU_INFO_COUNT, &cpu_count) != SYS_OK) {
    return 13;
  }
  int (*const tests[])(void) = {test_clock, test_arguments, test_waking,
                                test_contention};
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    int failed_step = tests[i]();
    if (failed_step != 0) {
      return failed_step;
    }
  }
  return wait_memory_used(used_before) ? 0 : 14;
}
