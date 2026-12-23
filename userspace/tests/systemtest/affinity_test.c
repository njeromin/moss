#include "affinity_test.h"

#include <stdbool.h>
#include <stdint.h>
#include <syscall.h>
#include "limits_test.h"

#define MILLISECOND 1000000ULL
#define WORKERS 4
#define MOVES 1000
// Each may take a whole time slice.
#define SAMPLES 4
#define NOWHERE SIZE_MAX

static size_t cpu_count;
static uint32_t wake;
static uint32_t done;
static volatile bool stop;
static volatile bool failed;
static uint32_t workers[WORKERS];
// Where each thread last ran.
static volatile size_t seen[WORKERS];
// How often watch_cpu found itself on each of the first CPUs.
static volatile unsigned visits[2];
// When watch_cpu last found itself on another CPU than before.
static volatile uint64_t arrival;

static uint64_t read_time(void) {
  uint64_t time;
  __asm__ volatile("rdtime %0" : "=r"(time));
  return time;
}

static size_t current_cpu(void) {
  size_t cpu = NOWHERE;
  sys_cpu_info(CPU_INFO_CURRENT, &cpu);
  return cpu;
}

static bool pin(uint32_t task, size_t cpu) {
  struct cpu_set set = {0};
  cpu_set_add(&set, cpu);
  return sys_task_set_affinity(task, &set) == SYS_OK;
}

static void pause_for(uint64_t duration) {
  uint32_t never;
  uint64_t bits;
  if (sys_notification_create(CAP_SLOT_ANY, &never) == SYS_OK) {
    sys_notification_wait(never, duration, &bits);
    sys_cap_delete(never);
  }
}

static unsigned next_random(unsigned* state) {
  *state = *state * 1103515245 + 12345;
  return *state >> 16;
}

static bool start_worker(size_t index, void (*entry)(uintptr_t), size_t cpu) {
  seen[index] = NOWHERE;
  return sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)entry, index, CAP_SLOT_ANY,
                         &workers[index]) == SYS_OK &&
         (cpu == NOWHERE || pin(workers[index], cpu)) &&
         sys_task_start(workers[index], 0) == SYS_OK;
}

static bool wait_done(size_t count) {
  // Each thread sets its own bit.
  uint64_t waiting = (1ULL << count) - 1;
  while (waiting != 0) {
    uint64_t bits;
    if (sys_notification_wait(done, 5000 * MILLISECOND, &bits) != SYS_OK) {
      return false;
    }
    waiting &= ~bits;
  }
  for (size_t i = 0; i < count; ++i) {
    if (sys_cap_delete(workers[i]) != SYS_OK) {
      return false;
    }
  }
  return !failed;
}

// Wait for a thread to run on a CPU, and check that it stays there.
static bool settles(size_t index, size_t cpu) {
  for (int i = 0; seen[index] != cpu; ++i) {
    if (i == 500) {
      return false;
    }
    pause_for(MILLISECOND);
  }
  for (int i = 0; i < SAMPLES; ++i) {
    if (seen[index] != cpu) {
      return false;
    }
    sys_yield();
  }
  return true;
}

static int test_arguments(void) {
  struct cpu_set set = {0};
  size_t value;
  if (sys_cpu_info(CPU_INFO_COUNT, &cpu_count) != SYS_OK || cpu_count == 0 ||
      sys_cpu_info(2, &value) != SYS_ERR_INVALID_ARG ||
      current_cpu() >= cpu_count) {
    return 1;
  }
  if (sys_task_set_affinity(CAP_SLOT_TASK, &set) != SYS_ERR_INVALID_ARG ||
      sys_task_set_affinity(CAP_SLOT_TASK, (const struct cpu_set*)16) !=
          SYS_ERR_INVALID_ARG ||
      sys_task_set_affinity(CAP_SLOT_VSPACE, NULL) != SYS_ERR_INVALID_CAP) {
    return 2;
  }
  // Only CPUs which do not exist.
  cpu_set_add(&set, cpu_count);
  cpu_set_add(&set, CPU_SET_MAX_CPUS - 1);
  if (sys_task_set_affinity(CAP_SLOT_TASK, &set) != SYS_ERR_INVALID_ARG) {
    return 3;
  }
  cpu_set_add(&set, 0);
  return sys_task_set_affinity(CAP_SLOT_TASK, &set) == SYS_OK &&
                 current_cpu() == 0
             ? 0
             : 4;
}

static int test_self(void) {
  for (int round = 0; round < 20; ++round) {
    for (size_t cpu = 0; cpu < cpu_count; ++cpu) {
      if (!pin(CAP_SLOT_TASK, cpu) || current_cpu() != cpu) {
        return 5;
      }
      sys_yield();
      if (current_cpu() != cpu) {
        return 6;
      }
    }
  }
  // It also wakes up there.
  for (size_t cpu = 0; cpu < cpu_count; ++cpu) {
    pin(CAP_SLOT_TASK, cpu);
    pause_for(MILLISECOND);
    if (current_cpu() != cpu) {
      return 7;
    }
  }
  return sys_task_set_affinity(CAP_SLOT_TASK, NULL) == SYS_OK ? 0 : 8;
}

static void watch_cpu(uintptr_t index) {
  while (!stop) {
    size_t cpu = current_cpu();
    if (cpu < 2) {
      ++visits[cpu];
    }
    if (seen[index] != cpu) {
      arrival = read_time();
      seen[index] = cpu;
    }
  }
  sys_notification_signal(done, 1ULL << index);
  sys_exit(0);
}

// Move a thread which is running, and one which is waiting for its turn because this
// one runs on the same CPU.
static int test_running(void) {
  stop = false;
  size_t last = cpu_count - 1;
  if (!start_worker(0, watch_cpu, last) || !settles(0, last)) {
    return 9;
  }
  for (int round = 0; round < 3; ++round) {
    for (size_t cpu = 0; cpu < cpu_count; ++cpu) {
      if (!pin(workers[0], cpu) || !settles(0, cpu)) {
        return 10;
      }
      size_t next = (cpu + 1) % cpu_count;
      if (!pin(CAP_SLOT_TASK, cpu) || !pin(workers[0], next) ||
          !settles(0, next) ||
          sys_task_set_affinity(CAP_SLOT_TASK, NULL) != SYS_OK) {
        return 11;
      }
    }
  }
  // With a set of several, it only uses those.
  if (cpu_count > 2) {
    struct cpu_set set = {0};
    cpu_set_add(&set, 1);
    cpu_set_add(&set, 2);
    if (sys_task_set_affinity(workers[0], &set) != SYS_OK) {
      return 12;
    }
    pause_for(20 * MILLISECOND);
    for (int i = 0; i < SAMPLES; ++i) {
      if (seen[0] != 1 && seen[0] != 2) {
        return 13;
      }
      sys_yield();
    }
  }
  stop = true;
  return wait_done(1) ? 0 : 14;
}

// Moves take effect without waiting for the end of a time slice.
static int test_prompt(void) {
  if (cpu_count < 2) {
    return 0;
  }
  stop = false;
  if (!start_worker(0, watch_cpu, 0) || !settles(0, 0)) {
    return 25;
  }
  // This one shares a CPU with the thread, which is thus waiting for its turn. It
  // must not get that once it has been moved, whether this one blocks or yields.
  for (int i = 0; i < 10; ++i) {
    if (!pin(CAP_SLOT_TASK, 0) || !pin(workers[0], 0) || !settles(0, 0)) {
      return 26;
    }
    unsigned before = visits[0];
    pin(workers[0], 1);
    if (i % 2 == 0) {
      sys_yield();
    } else {
      pause_for(MILLISECOND);
    }
    // It may have been interrupted just before counting.
    if (!settles(0, 1) || visits[0] - before > 1) {
      return 27;
    }
  }
  // Use the fastest of several, in case the computer running this is busy.
  uint64_t fastest = UINT64_MAX;
  for (size_t i = 0; i < 10; ++i) {
    // Once this has left, the thread runs alone with a new time slice.
    size_t cpu = i % 2;
    pin(CAP_SLOT_TASK, cpu);
    uint64_t start = read_time();
    pin(workers[0], cpu);
    while (seen[0] != cpu) {
      sys_yield();
    }
    uint64_t taken = arrival - start;
    if (taken < fastest) {
      fastest = taken;
    }
  }
  // The time counts in units of 100 ns on this machine, and a slice is 10 ms.
  if (fastest > 40000 || sys_task_set_affinity(CAP_SLOT_TASK, NULL) != SYS_OK) {
    return 28;
  }
  stop = true;
  return wait_done(1) ? 0 : 29;
}

static void report_when_woken(uintptr_t index) {
  uint64_t bits;
  while (!stop) {
    sys_notification_wait(wake, TIMEOUT_FOREVER, &bits);
    seen[index] = current_cpu();
    sys_notification_signal(done, 1ULL << 32);
  }
  sys_notification_signal(done, 1ULL << index);
  sys_exit(0);
}

static int test_sleeping(void) {
  uint64_t bits;
  stop = false;
  if (!start_worker(0, report_when_woken, NOWHERE)) {
    return 15;
  }
  for (size_t i = 0; i < 4 * cpu_count; ++i) {
    // Let it fall asleep, except for some of the time.
    if (i % 4 != 3) {
      pause_for(MILLISECOND);
    }
    size_t cpu = i % cpu_count;
    if (!pin(workers[0], cpu) || sys_notification_signal(wake, 1) != SYS_OK ||
        sys_notification_wait(done, 1000 * MILLISECOND, &bits) != SYS_OK ||
        seen[0] != cpu) {
      return 16;
    }
  }
  stop = true;
  sys_notification_signal(wake, 1);
  return wait_done(1) ? 0 : 17;
}

static void move_itself(uintptr_t index) {
  unsigned state = (unsigned)index;
  for (int i = 0; i < MOVES && !failed; ++i) {
    size_t cpu = next_random(&state) % cpu_count;
    if (!pin(workers[index], cpu) || current_cpu() != cpu) {
      failed = true;
    }
    if (i % 16 == 0) {
      pause_for(MILLISECOND / 20);
      failed = failed || current_cpu() != cpu;
    }
  }
  sys_notification_signal(done, 1ULL << index);
  sys_exit(0);
}

// Many moves at once. A thread must never run on two CPUs, or get lost.
static int test_many(void) {
  failed = false;
  for (size_t i = 0; i < WORKERS; ++i) {
    if (!start_worker(i, move_itself, i % cpu_count)) {
      return 18;
    }
  }
  if (!wait_done(WORKERS)) {
    return 19;
  }
  stop = false;
  for (size_t i = 0; i < WORKERS; ++i) {
    if (!start_worker(i, watch_cpu, NOWHERE)) {
      return 20;
    }
  }
  unsigned state = 1;
  for (int i = 0; i < MOVES; ++i) {
    size_t index = next_random(&state) % WORKERS;
    if (!pin(workers[index], next_random(&state) % cpu_count)) {
      return 21;
    }
  }
  for (size_t i = 0; i < WORKERS; ++i) {
    size_t cpu = (i + 1) % cpu_count;
    if (!pin(workers[i], cpu) || !settles(i, cpu)) {
      return 22;
    }
  }
  stop = true;
  return wait_done(WORKERS) ? 0 : 23;
}

int affinity_test(void) {
  size_t used_before = memory_used(CAP_SLOT_VSPACE);
  if (sys_notification_create(CAP_SLOT_ANY, &wake) != SYS_OK ||
      sys_notification_create(CAP_SLOT_ANY, &done) != SYS_OK) {
    return 24;
  }
  int (*const tests[])(void) = {test_arguments, test_self,     test_running,
                                test_prompt,    test_sleeping, test_many};
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    int failed_step = tests[i]();
    if (failed_step != 0) {
      return failed_step;
    }
  }
  sys_cap_delete(wake);
  sys_cap_delete(done);
  return wait_memory_used(used_before) ? 0 : 30;
}
