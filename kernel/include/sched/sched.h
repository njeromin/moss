#pragma once

#include <proc/task.h>

struct trap_frame;

void sched_init(void);

void sched_schedule(struct task* task);

void sched_preempt(void);

_Noreturn void sched_exit(int status);

// Stop running the current task and run others. Another CPU may resume the task as
// soon as it can take lock, which the caller holds with interrupts disabled. It
// is dropped once this CPU has left the task's kernel stack. Then calls
// release(object), unless release is NULL.
_Noreturn void sched_block_current(enum task_state block_state,
                                   struct spinlock* lock,
                                   void (*release)(void* object), void* object);

void sched_start(void);

struct task* sched_current_task(void);
