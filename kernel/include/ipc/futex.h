#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sync/spinlock.h>
#include <sched/wait.h>

struct user_space;

#define FUTEX_QUEUES 16

// Threads of one process which sleep until told that a word in its memory has
// changed. Zero-initialised. Must outlive the tasks of the process.
struct futexes {
  // Held from checking a word until the task is in a queue, so that whoever changes
  // the word and then wakes its waiters cannot miss it.
  struct spinlock lock;
  // Chosen by address. Addresses which share one are still told apart.
  struct wait_queue queues[FUTEX_QUEUES];
};

// Block the current task, which must belong to the process, if the word has the
// expected value. The system call returns when the task is woken. This only returns
// if it does not block, with a syscall error code.
int futex_wait(struct futexes* futexes, struct user_space* space,
               uintptr_t address, uint32_t expected, uint64_t timeout_ns);

// Wake up to this many tasks, those which have waited longest first.
int futex_wake(struct futexes* futexes, uintptr_t address, size_t count,
               size_t* out_woken);
