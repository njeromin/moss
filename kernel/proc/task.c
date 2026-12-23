#include <proc/task.h>

#include <arch/memory/layout.h>
#include <arch/memory/paging.h>
#include <arch/user.h>
#include <common/memory.h>
#include <common/syscall.h>
#include <memory/budget.h>
#include <memory/frame.h>
#include <memory/kernel_stack.h>
#include <memory/pmm.h>
#include <memory/user_space.h>
#include <sync/spinlock.h>
#include <sched/sched.h>

static size_t next_tid = 1;
static struct budget_cache task_cache;

int tasks_init(void) {
  return budget_cache_init(&task_cache, sizeof(struct task));
}

struct task* task_create(struct process* proc, uintptr_t entry_point,
                         uintptr_t arg0) {
  if (proc == NULL || entry_point == 0) {
    return NULL;
  }

  struct task* task = budget_zalloc(proc->budget, &task_cache);
  if (task == NULL) {
    return NULL;
  }

  task->references = 1;
  task->tid = __atomic_fetch_add(&next_tid, 1, __ATOMIC_RELAXED);
  task->process = proc;

  task->kernel_stack = kernel_stack_create(proc->budget);
  if (task->kernel_stack == NULL) {
    budget_free(proc->budget, &task_cache, task);
    return NULL;
  }

  size_t user_stack_slot = task->tid - 1;
  virt_addr_t user_stack_top =
      USER_STACK_TOP - (user_stack_slot * (USER_STACK_SIZE + PMM_FRAME_SIZE));
  virt_addr_t user_stack_base = user_stack_top - USER_STACK_SIZE;

  task->user_stack_base = user_stack_base;
  task->user_stack_size = USER_STACK_SIZE;

  struct frame_object* user_stack =
      frame_create(proc->budget, USER_STACK_SIZE / PMM_FRAME_SIZE);
  int map_result = SYS_ERR_NO_MEM;
  if (user_stack != NULL) {
    map_result = user_space_map_frame(
        &proc->memory_space, user_stack_base,
        (struct frame_view){.frame = user_stack, .size = USER_STACK_SIZE},
        PAGE_USER | PAGE_READ | PAGE_WRITE, NULL);
    frame_release(user_stack);
  }
  if (map_result != SYS_OK) {
    kernel_stack_destroy(task->kernel_stack, proc->budget);
    budget_free(proc->budget, &task_cache, task);
    return NULL;
  }

  task->trap_frame = (struct trap_frame*)(kernel_stack_top(task->kernel_stack) -
                                          sizeof(struct trap_frame));
  arch_user_context_init(task->trap_frame, entry_point, user_stack_top, arg0);

  process_retain(proc);
  task->state = TASK_STATE_NEW;
  task->priority = TASK_DEFAULT_PRIORITY;
  task->time_slice_remaining = TASK_DEFAULT_TIME_SLICE;
  task->assigned_cpu = 0;
  spinlock_init(&task->affinity_lock);
  memory_set(&task->affinity, 0xff, sizeof(task->affinity));

  return task;
}

void task_retain(struct task* task) {
  __atomic_fetch_add(&task->references, 1, __ATOMIC_RELAXED);
}

static void unmap_user_stack(struct task* task) {
  if (task->user_stack_base != 0) {
    // Fails harmlessly if the process has unmapped it or has ended.
    user_space_unmap(&task->process->memory_space, task->user_stack_base,
                     task->user_stack_size);
    task->user_stack_base = 0;
  }
}

void task_release(struct task* task) {
  if (__atomic_sub_fetch(&task->references, 1, __ATOMIC_ACQ_REL) != 0) {
    return;
  }
  unmap_user_stack(task);
  // The task keeps the budget until it is freed, but may be the last to keep the
  // process.
  struct memory_budget* budget = task->process->budget;
  kernel_stack_destroy(task->kernel_stack, budget);
  process_release(task->process);
  budget_free(budget, &task_cache, task);
}

bool task_start(struct task* task, uint8_t priority) {
  struct process* proc = task->process;
  bool irq = spin_lock_irqsave(&proc->lock);
  if (proc->dying || task->state != TASK_STATE_NEW) {
    spin_unlock_irqrestore(&proc->lock, irq);
    return false;
  }
  if (priority != 0) {
    task->priority = priority;
  }
  task->state = TASK_STATE_READY;
  task_retain(task);
  process_retain(proc);
  task->next = proc->tasks;
  if (task->next != NULL) {
    task->next->prev = task;
  }
  proc->tasks = task;
  spin_unlock_irqrestore(&proc->lock, irq);
  sched_schedule(task);
  return true;
}

bool task_must_exit(const struct task* task) {
  return __atomic_load_n(&task->process->dying, __ATOMIC_ACQUIRE);
}

void task_exited(struct task* task) {
  struct process* proc = task->process;
  unmap_user_stack(task);

  bool irq = spin_lock_irqsave(&proc->lock);
  task->state = TASK_STATE_DEAD;
  if (task->prev != NULL) {
    task->prev->next = task->next;
  } else {
    proc->tasks = task->next;
  }
  if (task->next != NULL) {
    task->next->prev = task->prev;
  }
  bool last = proc->tasks == NULL;
  if (last && !proc->dying) {
    proc->state = VSPACE_EXITED;
    proc->exit_status = task->exit_status;
    __atomic_store_n(&proc->dying, true, __ATOMIC_RELEASE);
  }
  spin_unlock_irqrestore(&proc->lock, irq);

  if (last) {
    process_teardown(proc);
  }
  task_release(task);
  process_release(proc);
}
