#include <ipc/futex.h>

#include <stdbool.h>
#include <common/syscall.h>
#include <memory/user_copy.h>
#include <proc/task.h>

// The part of an address which does not choose the queue tells its waiters apart.
#define KEY_UNIT (sizeof(uint32_t) * FUTEX_QUEUES)

_Static_assert((USER_STACK_TOP - 1) / KEY_UNIT <= UINT32_MAX,
               "Keys must be unique in each queue");

static bool is_valid(uintptr_t address) {
  return address % sizeof(uint32_t) == 0 && address < USER_STACK_TOP;
}

static struct wait_queue* find_queue(struct futexes* futexes,
                                     uintptr_t address) {
  return &futexes->queues[address / sizeof(uint32_t) % FUTEX_QUEUES];
}

static uint32_t make_key(uintptr_t address) {
  return (uint32_t)(address / KEY_UNIT);
}

int futex_wait(struct futexes* futexes, struct user_space* space,
               uintptr_t address, uint32_t expected, uint64_t timeout_ns) {
  if (!is_valid(address)) {
    return SYS_ERR_INVALID_ARG;
  }
  int result = SYS_OK;
  uint32_t value;
  bool irq = spin_lock_irqsave(&futexes->lock);
  if (!load_user_word(space, address, &value)) {
    result = SYS_ERR_INVALID_ARG;
  } else if (value != expected) {
    result = SYS_ERR_WOULD_BLOCK;
  } else if (timeout_ns == 0) {
    result = SYS_ERR_TIMED_OUT;
  } else {
    // The task keeps its process, and thus the queue.
    wait_block(find_queue(futexes, address), make_key(address), timeout_ns,
               &futexes->lock, NULL, NULL);
  }
  spin_unlock_irqrestore(&futexes->lock, irq);
  return result;
}

int futex_wake(struct futexes* futexes, uintptr_t address, size_t count,
               size_t* out_woken) {
  *out_woken = 0;
  if (!is_valid(address)) {
    return SYS_ERR_INVALID_ARG;
  }
  struct wait_queue* queue = find_queue(futexes, address);
  // Those which are woken cannot wait again until this is done, so it ends.
  bool irq = spin_lock_irqsave(&futexes->lock);
  while (*out_woken < count) {
    struct task* task = wait_claim(queue, make_key(address));
    if (task == NULL) {
      break;
    }
    wait_resume(task, SYS_OK, 0);
    ++*out_woken;
  }
  spin_unlock_irqrestore(&futexes->lock, irq);
  return SYS_OK;
}
