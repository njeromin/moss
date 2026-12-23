#include <sched/sched.h>

#include <arch/cpu.h>
#include <arch/memory/layout.h>
#include <arch/smp.h>
#include <arch/timer.h>
#include <arch/user.h>
#include <common/memory.h>
#include <core/console.h>
#include <core/panic.h>
#include <memory/kernel_stack.h>
#include <memory/pmm.h>
#include <proc/task.h>
#include <sched/run_queue.h>
#include <sched/wait.h>
#include <smp/smp.h>

#define _CONSOLE_LOG_SUBJECT "sched"

struct sched_worker {
  struct task* current_task;
  struct run_queue run_queue;
  // Used while no task is running, since a task which blocks or exits here may
  // resume on another CPU or be destroyed.
  uintptr_t stack_top;
  // What to do once off the stack of a task which is blocking.
  struct spinlock* blocked_lock;
  void (*blocked_release)(void* object);
  void* blocked_object;
};

// Scheduler worker data, indexed by logical cpu id.
static struct sched_worker* scheds;

// Interrupt this CPU at the end of the running task's time slice, if any, or when
// a timeout expires.
static void program_timer(const struct task* running) {
  uint64_t deadline = wait_next_deadline();
  if (running != NULL) {
    uint64_t slice_end =
        arch_timer_get_ticks() +
        arch_timer_nanos_to_ticks((uint64_t)running->time_slice_remaining *
                                  1000000ULL);
    if (slice_end < deadline) {
      deadline = slice_end;
    }
  }
  arch_timer_set_deadline(deadline);
  arch_timer_enable_interrupt();
}

static void activate_task(struct sched_worker* sched, struct task* task,
                          size_t cpu_id) {
  task->state = TASK_STATE_RUNNING;
  task->assigned_cpu = cpu_id;
  sched->current_task = task;

  // Switch address space.
  vmm_switch_space(&task->process->memory_space.vmm);
  arch_user_fp_load(task->trap_frame, &task->fp_state);

  program_timer(task);
}

// If this changes right afterwards, the CPU gets an interrupt.
static bool may_run_here(struct task* task, size_t cpu_id) {
  bool irq = spin_lock_irqsave(&task->affinity_lock);
  bool allowed = cpu_set_contains(&task->affinity, cpu_id);
  spin_unlock_irqrestore(&task->affinity_lock, irq);
  return allowed;
}

// Call with the kernel address space loaded, as a user one could be destroyed at
// any time by a task on another CPU.
static _Noreturn void dispatch_sched_loop(void) {
  size_t cpu_id = arch_cpu_logical_id();
  struct sched_worker* sched = &scheds[cpu_id];

  sched->current_task = NULL;
  arch_interrupts_disable();
  for (;;) {
    wait_expire_timeouts();
    struct task* task = run_queue_pop(&sched->run_queue);

    if (task == NULL) {
      program_timer(NULL);
      arch_cpu_idle();
      continue;
    }

    if (task_must_exit(task)) {
      task_exited(task);
      continue;
    }
    if (!may_run_here(task, cpu_id)) {
      sched_schedule(task);
      continue;
    }
    activate_task(sched, task, cpu_id);
    arch_user_enter(task->trap_frame);
  }
}

static void cpu_start_sched(void) {
  size_t cpu_id = arch_cpu_logical_id();

  console_log(_CONSOLE_LOG_SUBJECT, "Starting worker on cpu %u.\n", cpu_id);

  vmm_switch_space(vmm_get_kernel_space());
  dispatch_sched_loop();
}

static void init_worker(struct sched_worker* sched) {
  sched->current_task = NULL;
  struct kernel_stack* stack = kernel_stack_create(NULL);
  if (stack == NULL) {
    kpanic("Failed to allocate a scheduler stack.\n");
  }
  sched->stack_top = kernel_stack_top(stack);
  run_queue_init(&sched->run_queue);
}

void sched_init(void) {
  console_log(_CONSOLE_LOG_SUBJECT, "Initialising scheduler.\n");

  // Allocate space for scheduler workers.
  size_t cpu_count = smp_cpu_count();
  size_t scheds_size = sizeof(struct sched_worker) * cpu_count;
  uintptr_t scheds_phys_addr;
  if (pmm_alloc(align_up(scheds_size, PMM_FRAME_SIZE) / PMM_FRAME_SIZE,
                &scheds_phys_addr) != PMM_OK) {
    kpanic("Failed to allocate space for scheduler workers.");
  }
  scheds = (struct sched_worker*)arch_phys_to_virt(scheds_phys_addr);
  memory_set(scheds, 0, scheds_size);

  if (cpu_count > CPU_SET_MAX_CPUS) {
    console_log(_CONSOLE_LOG_SUBJECT, "Only the first %u CPUs run tasks.\n",
                (unsigned)CPU_SET_MAX_CPUS);
  }
  wait_init(cpu_count);

  // Initialise each worker.
  for (size_t i = 0; i < cpu_count; i++) {
    init_worker(&scheds[i]);
  }
}

void sched_schedule(struct task* task) {
  if (task == NULL) {
    return;
  }

  bool irq = spin_lock_irqsave(&task->affinity_lock);
  size_t cpu_count = smp_cpu_count();
  size_t best_cpu_id = 0;
  size_t min_count = SIZE_MAX;
  bool found_allowed_cpu = false;

  for (size_t cpu_id = 0; cpu_id < cpu_count; ++cpu_id) {
    // Check affinity
    if (!cpu_set_contains(&task->affinity, cpu_id)) {
      continue;
    }

    // Count the running task, so that idle CPUs are preferred. This is only a
    // hint, so it does not need the other CPU's lock.
    size_t count =
        __atomic_load_n(&scheds[cpu_id].run_queue.count, __ATOMIC_RELAXED) +
        (__atomic_load_n(&scheds[cpu_id].current_task, __ATOMIC_RELAXED) !=
         NULL);

    if (!found_allowed_cpu || count < min_count) {
      min_count = count;
      best_cpu_id = cpu_id;
      found_allowed_cpu = true;
    } else if (count == min_count) {
      // Prefer previous CPU or current CPU for cache locality.
      if (cpu_id == task->assigned_cpu || cpu_id == arch_cpu_logical_id()) {
        best_cpu_id = cpu_id;
      }
    }
  }

  if (!found_allowed_cpu) {
    kpanic("Task has no CPU to run on.\n");
  }

  // Assign and enqueue task. The affinity may change in between, so its CPU checks
  // again before running it.
  task->assigned_cpu = best_cpu_id;
  spin_unlock_irqrestore(&task->affinity_lock, irq);
  task->state = TASK_STATE_READY;
  run_queue_push(&scheds[best_cpu_id].run_queue, task);

  // If assigned to another core, send an IPI to wake it from arch_cpu_idle().
  if (best_cpu_id != arch_cpu_logical_id()) {
    smp_request_reschedule(best_cpu_id);
  }
}

void sched_interrupt(const struct task* task) {
  size_t cpu_id = task->assigned_cpu;
  if (cpu_id != arch_cpu_logical_id()) {
    smp_request_reschedule(cpu_id);
  }
}

void sched_set_affinity(struct task* task, const struct cpu_set* set) {
  bool irq = spin_lock_irqsave(&task->affinity_lock);
  memory_copy(&task->affinity, set, sizeof(task->affinity));
  bool must_move = !cpu_set_contains(set, task->assigned_cpu);
  spin_unlock_irqrestore(&task->affinity_lock, irq);
  if (must_move) {
    sched_interrupt(task);
  }
}

static void schedule_moved(void* task) {
  sched_schedule(task);
}

void sched_leave_cpu(void) {
  size_t cpu_id = arch_cpu_logical_id();
  struct task* current = scheds[cpu_id].current_task;
  if (may_run_here(current, cpu_id)) {
    return;
  }
  current->time_slice_remaining = TASK_DEFAULT_TIME_SLICE;
  // Another CPU must not run it before this one has left its stack.
  spin_lock_irqsave(&current->affinity_lock);
  sched_block_current(TASK_STATE_READY, &current->affinity_lock, schedule_moved,
                      current);
}

void sched_preempt(void) {
  size_t cpu_id = arch_cpu_logical_id();
  struct sched_worker* sched = &scheds[cpu_id];
  struct task* current = sched->current_task;

  if (current == NULL) {
    return;
  }

  wait_expire_timeouts();
  sched_leave_cpu();

  // Reset time slice and re-enqueue current task.
  current->time_slice_remaining = TASK_DEFAULT_TIME_SLICE;
  current->state = TASK_STATE_READY;
  run_queue_push(&sched->run_queue, current);

  // Take the next task, which is this one if there are no others.
  struct task* next = run_queue_pop(&sched->run_queue);
  while (next != current) {
    if (task_must_exit(next)) {
      task_exited(next);
    } else if (may_run_here(next, cpu_id)) {
      break;
    } else {
      sched_schedule(next);
    }
    next = run_queue_pop(&sched->run_queue);
  }

  if (next == current) {
    if (task_must_exit(current)) {
      sched_exit(-1);
    }
    current->state = TASK_STATE_RUNNING;
    program_timer(current);
    return;
  }

  // Only this CPU takes tasks from its queue, so nothing can run it before this.
  arch_user_fp_save(current->trap_frame, &current->fp_state);
  activate_task(sched, next, cpu_id);
  arch_user_enter(next->trap_frame);
}

static void finish_exit(void) {
  struct sched_worker* sched = &scheds[arch_cpu_logical_id()];
  struct task* task = sched->current_task;
  sched->current_task = NULL;
  vmm_switch_space(vmm_get_kernel_space());
  task_exited(task);
  dispatch_sched_loop();
}

_Noreturn void sched_exit(int status) {
  struct sched_worker* sched = &scheds[arch_cpu_logical_id()];
  sched->current_task->exit_status = status;
  arch_cpu_run_on_stack(sched->stack_top, finish_exit);
}

static void finish_blocking(void) {
  struct sched_worker* sched = &scheds[arch_cpu_logical_id()];
  sched->current_task = NULL;
  vmm_switch_space(vmm_get_kernel_space());
  // From here on, the task may run on another CPU, or exit there and free its
  // address space.
  spin_unlock_irqrestore(sched->blocked_lock, false);
  if (sched->blocked_release != NULL) {
    sched->blocked_release(sched->blocked_object);
  }
  dispatch_sched_loop();
}

_Noreturn void sched_block_current(enum task_state block_state,
                                   struct spinlock* lock,
                                   void (*release)(void* object),
                                   void* object) {
  struct sched_worker* sched = &scheds[arch_cpu_logical_id()];
  struct task* current = sched->current_task;
  arch_user_fp_save(current->trap_frame, &current->fp_state);
  current->state = block_state;
  sched->blocked_lock = lock;
  sched->blocked_release = release;
  sched->blocked_object = object;
  arch_cpu_run_on_stack(sched->stack_top, finish_blocking);
}

void sched_start(void) {
  smp_start_secondary_cpus(cpu_start_sched);
  cpu_start_sched();
}

struct task* sched_current_task(void) {
  if (scheds == NULL) {
    return NULL;
  }
  size_t cpu_id = arch_cpu_logical_id();
  return scheds[cpu_id].current_task;
}
