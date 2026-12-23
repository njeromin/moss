#pragma once

#include <proc/task.h>

struct trap_frame;

void sched_init(void);

void sched_schedule(struct task* task);

// Make the CPU which runs a task, if any, enter the scheduler soon.
void sched_interrupt(const struct task* task);

// Only run a task on these CPUs, at least one of which must exist. If it may not run
// where it is, it moves the next time that its CPU enters the scheduler, which is
// soon if it is running. For the current task, call sched_leave_cpu() afterwards.
void sched_set_affinity(struct task* task, const struct cpu_set* set);

// Move the current task if it may not run here. In that case, this does not return.
void sched_leave_cpu(void);

// May not return, if the current task must exit or another runs.
void sched_preempt(void);

// End the current task. Call with interrupts disabled.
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
