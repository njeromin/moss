#include <ipc/notification.h>

#include <common/syscall.h>
#include <memory/budget.h>

static struct budget_cache notification_cache;

int init_notifications(void) {
  return budget_cache_init(&notification_cache, sizeof(struct notification));
}

int notification_create(struct memory_budget* budget,
                        struct notification** out) {
  struct notification* notification =
      budget_zalloc(budget, &notification_cache);
  if (notification == NULL) {
    return SYS_ERR_NO_MEM;
  }
  spinlock_init(&notification->lock);
  notification->references = 1;
  notification->budget = budget;
  *out = notification;
  return SYS_OK;
}

void notification_retain(struct notification* notification) {
  bool irq = spin_lock_irqsave(&notification->lock);
  ++notification->references;
  spin_unlock_irqrestore(&notification->lock, irq);
}

void notification_release(struct notification* notification) {
  bool irq = spin_lock_irqsave(&notification->lock);
  bool last = --notification->references == 0;
  spin_unlock_irqrestore(&notification->lock, irq);
  if (last) {
    wait_wake_all(&notification->waiters, UINT32_MAX, SYS_ERR_INVALID_CAP, 0);
    budget_free(notification->budget, &notification_cache, notification);
  }
}

void notification_signal(struct notification* notification, uint64_t bits) {
  bool irq = spin_lock_irqsave(&notification->lock);
  notification->bits |= bits;
  if (notification->bits != 0 &&
      wait_wake_one(&notification->waiters, SYS_OK, notification->bits)) {
    notification->bits = 0;
  }
  spin_unlock_irqrestore(&notification->lock, irq);
}

static void release_waited(void* object) {
  notification_release(object);
}

int notification_wait(struct notification* notification, uint64_t timeout_ns,
                      uint64_t* out_bits) {
  bool irq = spin_lock_irqsave(&notification->lock);
  if (notification->bits == 0 && timeout_ns != 0) {
    wait_block(&notification->waiters, UINT32_MAX, timeout_ns,
               &notification->lock, release_waited, notification);
  }
  *out_bits = notification->bits;
  notification->bits = 0;
  spin_unlock_irqrestore(&notification->lock, irq);
  return *out_bits != 0 ? SYS_OK : SYS_ERR_TIMED_OUT;
}
