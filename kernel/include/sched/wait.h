#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sync/spinlock.h>

struct task;

// Tasks blocked on one object, oldest first. Zero-initialised. Embed one in each
// object which can be waited on. Tasks are added while holding the object's own
// lock, so holding that lock is enough to rule out missed wakeups.
struct wait_queue {
  struct task* head;
  struct task* tail;
};

// A task's place in a wait queue and in its CPU's timeouts. Embedded in the
// task, so that neither blocking nor waking allocates memory.
struct task_wait {
  struct wait_queue* queue;  // NULL unless blocked.
  struct task* prev;
  struct task* next;
  uint32_t signals;

  bool has_timeout;
  size_t timeout_cpu;
  uint64_t deadline;
  struct task* timeout_prev;
  struct task* timeout_next;
};

void wait_init(size_t cpu_count);

// Block the current task until it is woken or the timeout expires, in which case
// its system call returns SYS_ERR_TIMED_OUT. Call with object_lock held and
// interrupts disabled. Once the task no longer runs on this CPU, calls
// release(object), which may drop the caller's reference to the object.
_Noreturn void wait_block(struct wait_queue* queue, uint32_t signals,
                          uint64_t timeout_ns, struct spinlock* object_lock,
                          void (*release)(void* object), void* object);

// Wake tasks waiting for any of these signals, making their system calls return
// result and value. The caller must keep the queue's object alive.
void wait_wake_all(struct wait_queue* queue, uint32_t signals, int result,
                   uint64_t value);
// Wake the oldest waiter, whatever its signals. Returns false if there is none.
bool wait_wake_one(struct wait_queue* queue, int result, uint64_t value);

// Take the waiter with exactly these signals out of the queue, without waking it.
// Returns NULL if there is none. It stays blocked, even if its process is dying,
// until it is passed to wait_resume.
struct task* wait_claim(struct wait_queue* queue, uint32_t signals);
void wait_resume(struct task* task, int result, uint64_t value);

// Wake a task so that it exits, as its process is dying. Returns false if it is
// not blocked.
bool wait_cancel(struct task* task);

// For the scheduler: this CPU's next timeout in timer ticks, or UINT64_MAX, and
// waking the tasks whose timeouts have passed.
uint64_t wait_next_deadline(void);
void wait_expire_timeouts(void);
