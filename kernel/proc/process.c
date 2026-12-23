#include <proc/process.h>

#include <memory/budget.h>
#include <proc/capabilities.h>
#include <proc/task.h>
#include <sched/sched.h>
#include <sched/wait.h>

static size_t next_pid = 1;
static struct budget_cache proc_cache;

// Processes which nothing refers to but which still own something. A chain of
// these, each holding the last capability to the next, could be long enough for
// recursion to overflow the kernel stack.
static struct spinlock unused_lock = SPINLOCK_INIT;
static struct process* unused;
static bool destroying_unused;

int processes_init(void) {
  return budget_cache_init(&proc_cache, sizeof(struct process));
}

struct process* process_create(struct memory_budget* budget) {
  struct process* proc = budget_zalloc(budget, &proc_cache);
  if (proc == NULL) {
    memory_budget_close(budget);
    return NULL;
  }

  proc->pid = __atomic_fetch_add(&next_pid, 1, __ATOMIC_RELAXED);
  proc->references = 1;
  proc->budget = budget;
  spinlock_init(&proc->lock);

  if (user_space_create(&proc->memory_space, budget) != VMM_OK) {
    budget_free(budget, &proc_cache, proc);
    memory_budget_close(budget);
    return NULL;
  }
  cap_table_init(&proc->capabilities);
  return proc;
}

void process_retain(struct process* proc) {
  __atomic_fetch_add(&proc->references, 1, __ATOMIC_RELAXED);
}

static void destroy_unused(struct process* proc) {
  proc->dying = true;
  // Emptying its table uses references to it.
  process_retain(proc);
  bool irq = spin_lock_irqsave(&unused_lock);
  proc->next_unused = unused;
  unused = proc;
  if (destroying_unused) {
    // Further up the stack, or on another CPU.
    spin_unlock_irqrestore(&unused_lock, irq);
    return;
  }
  destroying_unused = true;
  while (unused != NULL) {
    proc = unused;
    unused = proc->next_unused;
    spin_unlock_irqrestore(&unused_lock, irq);
    process_teardown(proc);
    process_release(proc);
    irq = spin_lock_irqsave(&unused_lock);
  }
  destroying_unused = false;
  spin_unlock_irqrestore(&unused_lock, irq);
}

void process_release(struct process* proc) {
  if (__atomic_sub_fetch(&proc->references, 1, __ATOMIC_ACQ_REL) != 0) {
    return;
  }
  // Tasks hold references, so there are none, and whoever tore it down is done.
  if (proc->dying) {
    budget_free(proc->budget, &proc_cache, proc);
  } else {
    destroy_unused(proc);
  }
}

void process_teardown(struct process* proc) {
  user_space_destroy(&proc->memory_space);
  cap_table_destroy(&proc->capabilities);
  // The process itself is still charged to it.
  memory_budget_close(proc->budget);
}

struct process_end process_get_end(struct process* proc) {
  bool irq = spin_lock_irqsave(&proc->lock);
  struct process_end end = {.state = proc->state, .status = proc->exit_status};
  spin_unlock_irqrestore(&proc->lock, irq);
  return end;
}

void process_kill(struct process* proc, uint32_t state, int status) {
  bool irq = spin_lock_irqsave(&proc->lock);
  bool first = !proc->dying;
  if (first) {
    proc->state = state;
    proc->exit_status = status;
  }
  __atomic_store_n(&proc->dying, true, __ATOMIC_RELEASE);
  for (struct task* task = proc->tasks; task != NULL; task = task->next) {
    // A task which blocks from now on notices by itself.
    if (!wait_cancel(task)) {
      sched_interrupt(task);
    }
  }
  bool no_tasks = first && proc->tasks == NULL;
  spin_unlock_irqrestore(&proc->lock, irq);
  if (no_tasks) {
    process_teardown(proc);
  }
}

struct process* process_from_capabilities(struct capability_table* table) {
  return (struct process*)((uintptr_t)table -
                           offsetof(struct process, capabilities));
}
