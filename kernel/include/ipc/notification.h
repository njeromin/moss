#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sync/spinlock.h>
#include <sched/wait.h>

// A word of pending bits which tasks can sleep on. Signalling sets bits, merging
// with any already pending; waiting returns and clears all of them.
struct notification {
  struct memory_budget* budget;
  struct spinlock lock;
  size_t references;
  uint64_t bits;
  struct wait_queue waiters;
};

int init_notifications(void);

// The caller owns one reference. Capabilities and bindings each hold one.
// Charged to the budget until it is freed.
int notification_create(struct memory_budget* budget,
                        struct notification** out);
void notification_retain(struct notification* notification);
// Dropping the last reference makes any remaining waits fail with
// SYS_ERR_INVALID_CAP, since nothing can signal them any more.
void notification_release(struct notification* notification);

// Never allocates, so it may be called from interrupt handlers.
void notification_signal(struct notification* notification, uint64_t bits);

// If it returns, the caller still owns its reference. If it blocks instead, it
// drops the reference and the system call returns when the task is woken.
int notification_wait(struct notification* notification, uint64_t timeout_ns,
                      uint64_t* out_bits);
