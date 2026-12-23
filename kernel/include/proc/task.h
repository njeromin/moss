#pragma once

#include <arch/memory/paging.h>
#include <asm/trap_layout.h>
#include <common/cpu_set.h>
#include <common/syscall.h>
#include <sync/spinlock.h>
#include <proc/capabilities.h>
#include <proc/process.h>
#include <sched/wait.h>

#define TASK_DEFAULT_PRIORITY 10
#define TASK_DEFAULT_TIME_SLICE 10

#define USER_STACK_SIZE (64 * 1024)
#define USER_STACK_TOP 0x0000003fffff0000ULL

enum task_state {
  TASK_STATE_NEW,
  TASK_STATE_READY,
  TASK_STATE_RUNNING,
  TASK_STATE_BLOCKED_IPC,
  TASK_STATE_BLOCKED_TIME,
  TASK_STATE_DEAD,
};

struct task {
  size_t references;  // Capabilities, and itself between starting and exiting.
  struct trap_frame* trap_frame;
  struct fp_state fp_state;  // Out of date while running.

  size_t tid;
  // Holds a reference while running, and another while own_slots is zero.
  struct process* process;
  // Capabilities to the task in its own process's table, which protects this.
  size_t own_slots;
  // Place in the process's list, from starting until exiting.
  struct task* prev;
  struct task* next;

  enum task_state state;
  int exit_status;
  uint8_t priority;
  uint32_t time_slice_remaining;
  // Protects the affinity, and choosing a CPU which it allows.
  struct spinlock affinity_lock;
  size_t assigned_cpu;
  struct cpu_set affinity;
  struct task_wait wait;
  struct channel_call call;  // While waiting for a reply.
  struct task* run_next;     // In a run queue.

  // Zero once the task has exited and its stack is unmapped.
  virt_addr_t user_stack_base;
  size_t user_stack_size;

  struct kernel_stack* kernel_stack;
};

int tasks_init(void);

// Create a task which has not been started, charged to its process. The caller owns a reference.
struct task* task_create(struct process* proc, uintptr_t entry_point,
                         uintptr_t arg0);

void task_retain(struct task* task);
void task_release(struct task* task);

// Fails if the task was started before or its process has ended. Zero keeps the
// priority it has.
bool task_start(struct task* task, uint8_t priority);

// Whether the task must exit instead of returning to user mode or blocking.
bool task_must_exit(const struct task* task);

// Finish a started task which will not run again. No CPU may be using its kernel
// stack or have its address space loaded. The last task ends the process.
void task_exited(struct task* task);
