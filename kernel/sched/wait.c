#include <sched/wait.h>

#include <arch/memory/layout.h>
#include <arch/smp.h>
#include <arch/timer.h>
#include <arch/user.h>
#include <common/memory.h>
#include <common/syscall.h>
#include <core/panic.h>
#include <memory/pmm.h>
#include <proc/task.h>
#include <sched/sched.h>

// Tasks which blocked with a timeout on one CPU, earliest first. That CPU's timer
// wakes them.
struct cpu_timeouts {
  struct task* head;
  // The head's deadline, readable without the lock.
  uint64_t next_deadline;
};

static struct cpu_timeouts* timeouts;

// Protects every wait queue and timeout list. One lock lets a timeout remove its
// task from an object's queue without knowing whether the object still exists.
// Taken after an object's lock and before a run queue's.
static struct spinlock wait_lock = SPINLOCK_INIT;

void wait_init(size_t cpu_count) {
  size_t size = cpu_count * sizeof(struct cpu_timeouts);
  uintptr_t phys;
  if (pmm_alloc(align_up(size, PMM_FRAME_SIZE) / PMM_FRAME_SIZE, &phys) !=
      PMM_OK) {
    kpanic("Failed to allocate timeout lists.\n");
  }
  timeouts = (struct cpu_timeouts*)arch_phys_to_virt(phys);
  for (size_t i = 0; i < cpu_count; ++i) {
    timeouts[i] = (struct cpu_timeouts){.next_deadline = UINT64_MAX};
  }
}

static void update_next_deadline(struct cpu_timeouts* list) {
  __atomic_store_n(&list->next_deadline,
                   list->head != NULL ? list->head->wait.deadline : UINT64_MAX,
                   __ATOMIC_RELAXED);
}

static void add_timeout(struct task* task, uint64_t timeout_ns) {
  struct task_wait* wait = &task->wait;
  wait->has_timeout = timeout_ns != TIMEOUT_FOREVER;
  if (!wait->has_timeout) {
    return;
  }
  uint64_t now = arch_timer_get_ticks();
  uint64_t ticks = arch_timer_nanos_to_ticks(timeout_ns);
  wait->deadline = ticks < UINT64_MAX - now ? now + ticks : UINT64_MAX;
  wait->timeout_cpu = arch_cpu_logical_id();

  struct cpu_timeouts* list = &timeouts[wait->timeout_cpu];
  struct task* prev = NULL;
  struct task* next = list->head;
  while (next != NULL && next->wait.deadline <= wait->deadline) {
    prev = next;
    next = next->wait.timeout_next;
  }
  wait->timeout_prev = prev;
  wait->timeout_next = next;
  if (prev != NULL) {
    prev->wait.timeout_next = task;
  } else {
    list->head = task;
  }
  if (next != NULL) {
    next->wait.timeout_prev = task;
  }
  update_next_deadline(list);
}

static void remove_timeout(struct task_wait* wait) {
  if (!wait->has_timeout) {
    return;
  }
  struct cpu_timeouts* list = &timeouts[wait->timeout_cpu];
  if (wait->timeout_prev != NULL) {
    wait->timeout_prev->wait.timeout_next = wait->timeout_next;
  } else {
    list->head = wait->timeout_next;
  }
  if (wait->timeout_next != NULL) {
    wait->timeout_next->wait.timeout_prev = wait->timeout_prev;
  }
  update_next_deadline(list);
}

static void leave_queue(struct task* task) {
  struct task_wait* wait = &task->wait;
  if (wait->prev != NULL) {
    wait->prev->wait.next = wait->next;
  } else {
    wait->queue->head = wait->next;
  }
  if (wait->next != NULL) {
    wait->next->wait.prev = wait->prev;
  } else {
    wait->queue->tail = wait->prev;
  }
  wait->queue = NULL;
  remove_timeout(wait);
}

void wait_resume(struct task* task, int result, uint64_t value) {
  arch_user_context_set_results(task->trap_frame, (uintptr_t)result, value);
  sched_schedule(task);
}

static void wake(struct task* task, int result, uint64_t value) {
  leave_queue(task);
  wait_resume(task, result, value);
}

_Noreturn void wait_block(struct wait_queue* queue, uint32_t signals,
                          uint64_t timeout_ns, struct spinlock* object_lock,
                          void (*release)(void* object), void* object) {
  struct task* task = sched_current_task();
  spin_lock_irqsave(&wait_lock);
  // Checked with the lock held, so wait_cancel either finds the task in the queue
  // or was called before this.
  if (task_must_exit(task)) {
    spin_unlock_irqrestore(&wait_lock, false);
    spin_unlock_irqrestore(object_lock, false);
    if (release != NULL) {
      release(object);
    }
    sched_exit(-1);
  }
  task->wait.queue = queue;
  task->wait.signals = signals;
  task->wait.prev = queue->tail;
  task->wait.next = NULL;
  if (queue->tail != NULL) {
    queue->tail->wait.next = task;
  } else {
    queue->head = task;
  }
  queue->tail = task;
  add_timeout(task, timeout_ns);

  // Nobody can wake the task until the scheduler drops wait_lock, which it does
  // after leaving the task's kernel stack.
  spin_unlock_irqrestore(object_lock, false);
  sched_block_current(TASK_STATE_BLOCKED_IPC, &wait_lock, release, object);
}

void wait_wake_all(struct wait_queue* queue, uint32_t signals, int result,
                   uint64_t value) {
  bool irq = spin_lock_irqsave(&wait_lock);
  struct task* task = queue->head;
  while (task != NULL) {
    struct task* next = task->wait.next;
    if (task->wait.signals & signals) {
      wake(task, result, value);
    }
    task = next;
  }
  spin_unlock_irqrestore(&wait_lock, irq);
}

bool wait_wake_one(struct wait_queue* queue, int result, uint64_t value) {
  bool irq = spin_lock_irqsave(&wait_lock);
  struct task* task = queue->head;
  if (task != NULL) {
    wake(task, result, value);
  }
  spin_unlock_irqrestore(&wait_lock, irq);
  return task != NULL;
}

struct task* wait_claim(struct wait_queue* queue, uint32_t signals) {
  bool irq = spin_lock_irqsave(&wait_lock);
  struct task* task = queue->head;
  while (task != NULL && task->wait.signals != signals) {
    task = task->wait.next;
  }
  if (task != NULL) {
    leave_queue(task);
  }
  spin_unlock_irqrestore(&wait_lock, irq);
  return task;
}

bool wait_cancel(struct task* task) {
  bool irq = spin_lock_irqsave(&wait_lock);
  bool blocked = task->wait.queue != NULL;
  if (blocked) {
    wake(task, SYS_ERR_INVALID_CAP, 0);
  }
  spin_unlock_irqrestore(&wait_lock, irq);
  return blocked;
}

uint64_t wait_next_deadline(void) {
  return __atomic_load_n(&timeouts[arch_cpu_logical_id()].next_deadline,
                         __ATOMIC_RELAXED);
}

void wait_expire_timeouts(void) {
  if (arch_timer_get_ticks() < wait_next_deadline()) {
    return;
  }
  bool irq = spin_lock_irqsave(&wait_lock);
  struct cpu_timeouts* list = &timeouts[arch_cpu_logical_id()];
  while (list->head != NULL &&
         list->head->wait.deadline <= arch_timer_get_ticks()) {
    wake(list->head, SYS_ERR_TIMED_OUT, 0);
  }
  spin_unlock_irqrestore(&wait_lock, irq);
}
