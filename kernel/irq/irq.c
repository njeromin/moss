#include <irq/irq.h>

#include <stddef.h>
#include <arch/memory/layout.h>
#include <common/memory.h>
#include <common/syscall.h>
#include <core/console.h>
#include <core/panic.h>
#include <memory/budget.h>
#include <memory/pmm.h>
#include <sync/spinlock.h>
#include <irq/driver.h>

#define _CONSOLE_LOG_SUBJECT "irq"

struct irq_line {
  struct spinlock lock;
  uint32_t line;
  bool shared;  // Valid while owners is not NULL.
  // Claimed but not completed. The controller will not deliver the line again
  // until every notified owner acknowledges it. Completing it earlier would make
  // a device which is still asserting its line interrupt a second time.
  bool in_service;
  bool masked;
  size_t pending_acks;
  struct irq* owners;
};

struct irq {
  struct irq_line* line;
  struct memory_budget* budget;
  size_t references;
  struct notification* notification;
  uint64_t bits;
  bool enabled;      // Bound and acknowledged at least once since binding.
  bool pending_ack;  // Still holding up completion of the current interrupt.
  struct irq* next;
};

// Drivers built into this kernel, ending with NULL. The first to find a usable
// controller wins.
static const struct irq_fdt_driver* const drivers[] = {
#ifdef KERNEL_ARCH_RISCV64
    &plic_fdt_driver,
    &plic_legacy_fdt_driver,
#endif
    NULL,
};

static struct irq_controller controller;
static struct irq_line* irqs;  // Indexed by line. Entry zero is unused.
static struct budget_cache irq_cache;

struct probe_context {
  const struct irq_fdt_driver* driver;
  cpu_hardware_id_t boot_cpu;
};

static void probe(const struct fdt_device* device, void* context) {
  const struct probe_context* probe = context;
  if (irqs != NULL) {
    console_log(_CONSOLE_LOG_SUBJECT,
                "Ignoring controller at 0x%zx: only one is supported.\n",
                (size_t)device->regs);
    return;
  }
  probe->driver->probe(device, probe->boot_cpu);
}

void irq_init(const struct device_discovery_info* discovery,
              cpu_hardware_id_t boot_cpu) {
  for (size_t i = 0; drivers[i] != NULL && irqs == NULL; ++i) {
    struct probe_context context = {.driver = drivers[i], .boot_cpu = boot_cpu};
    device_tree_for_each(discovery, drivers[i]->compatible, probe, &context);
  }
  if (irqs == NULL) {
    console_log(_CONSOLE_LOG_SUBJECT,
                "No usable controller, so devices cannot interrupt.\n");
  }
}

bool irq_controller_register(const struct irq_controller* new_controller) {
  size_t size =
      ((size_t)new_controller->line_count + 1) * sizeof(struct irq_line);
  uintptr_t phys;
  if (irqs != NULL || budget_cache_init(&irq_cache, sizeof(struct irq)) != 0 ||
      pmm_alloc(align_up(size, PMM_FRAME_SIZE) / PMM_FRAME_SIZE, &phys) !=
          PMM_OK) {
    return false;
  }
  struct irq_line* table = (struct irq_line*)arch_phys_to_virt(phys);
  memory_set(table, 0, size);
  for (uint32_t line = 0; line <= new_controller->line_count; ++line) {
    spinlock_init(&table[line].lock);
    table[line].line = line;
    table[line].masked = true;
  }
  controller = *new_controller;
  irqs = table;
  return true;
}

static bool has_enabled_owner(const struct irq_line* line) {
  for (const struct irq* owner = line->owners; owner != NULL;
       owner = owner->next) {
    if (owner->enabled) {
      return true;
    }
  }
  return false;
}

// Reconcile hardware mask/completion state after an owner acknowledges,
// unbinds or is released. The caller holds line->lock.
static void update_line(struct irq_line* line) {
  if (!has_enabled_owner(line)) {
    if (!line->masked) {
      controller.ops->mask(line->line);
      line->masked = true;
    }
    // Otherwise the next owner's interrupts would never be delivered.
    if (line->in_service) {
      controller.ops->complete(line->line);
      line->in_service = false;
    }
    return;
  }
  if (line->pending_acks != 0) {
    return;
  }
  if (line->in_service) {
    controller.ops->complete(line->line);
    line->in_service = false;
  }
  if (line->masked) {
    controller.ops->unmask(line->line);
    line->masked = false;
  }
}

void irq_handle_external(void) {
  if (irqs == NULL) {
    kpanic("External interrupt without a controller.\n");
  }
  uint32_t line;
  while ((line = controller.ops->claim()) != 0) {
    if (line > controller.line_count) {
      kpanic("Interrupt controller reported unknown line %zu.\n", (size_t)line);
    }
    struct irq_line* state = &irqs[line];
    bool enabled = spin_lock_irqsave(&state->lock);
    // Owners may have gone or unbound since the line was claimed.
    size_t delivered = 0;
    for (struct irq* owner = state->owners; owner != NULL;
         owner = owner->next) {
      if (owner->enabled && owner->notification != NULL) {
        owner->pending_ack = true;
        ++state->pending_acks;
        notification_signal(owner->notification, owner->bits);
        ++delivered;
      }
    }
    if (delivered != 0) {
      state->in_service = true;
    } else {
      controller.ops->mask(line);
      state->masked = true;
      controller.ops->complete(line);
    }
    spin_unlock_irqrestore(&state->lock, enabled);
    if (delivered == 0) {
      console_log(_CONSOLE_LOG_SUBJECT, "Ignored line %zu: nothing owns it.\n",
                  (size_t)line);
    }
  }
}

struct irq_range irq_all_lines(void) {
  return (struct irq_range){.first = 1, .count = controller.line_count};
}

struct capability irq_range_to_cap(struct irq_range range, uint8_t rights) {
  return (struct capability){
      .type = CAP_TYPE_IRQ_RANGE,
      .rights = rights,
      .badge = range.count,
      .object = (void*)(uintptr_t)range.first,
  };
}

struct irq_range irq_range_from_cap(const struct capability* cap) {
  return (struct irq_range){
      .first = (uint32_t)(uintptr_t)cap->object,
      .count = (uint32_t)cap->badge,
  };
}

bool irq_range_slice(struct irq_range range, uint32_t first, uint32_t count,
                     struct irq_range* out) {
  if (count == 0 || first < range.first || first - range.first > range.count ||
      count > range.count - (first - range.first)) {
    return false;
  }
  *out = (struct irq_range){.first = first, .count = count};
  return true;
}

int irq_create(struct memory_budget* budget, struct irq_range range,
               uint32_t line, uint32_t flags, struct irq** out) {
  if ((flags & ~IRQ_SHARED) != 0 || !irq_range_slice(range, line, 1, &range)) {
    return SYS_ERR_INVALID_ARG;
  }
  struct irq* irq = budget_zalloc(budget, &irq_cache);
  if (irq == NULL) {
    return SYS_ERR_NO_MEM;
  }
  struct irq_line* state = &irqs[line];
  bool shared = (flags & IRQ_SHARED) != 0;
  bool enabled = spin_lock_irqsave(&state->lock);
  bool busy = state->owners != NULL && (!shared || !state->shared);
  if (!busy) {
    if (state->owners == NULL) {
      state->shared = shared;
    }
    irq->line = state;
    irq->budget = budget;
    irq->references = 1;
    irq->next = state->owners;
    state->owners = irq;
  }
  spin_unlock_irqrestore(&state->lock, enabled);
  if (busy) {
    budget_free(budget, &irq_cache, irq);
    return SYS_ERR_BUSY;
  }
  *out = irq;
  return SYS_OK;
}

void irq_retain(struct irq* irq) {
  struct irq_line* state = irq->line;
  bool enabled = spin_lock_irqsave(&state->lock);
  ++irq->references;
  spin_unlock_irqrestore(&state->lock, enabled);
}

// Remove an owner's binding and pending acknowledgement, returning its
// notification for the caller to release once the lock is dropped.
static struct notification* disconnect(struct irq* irq) {
  struct notification* notification = irq->notification;
  irq->notification = NULL;
  irq->bits = 0;
  irq->enabled = false;
  if (irq->pending_ack) {
    irq->pending_ack = false;
    --irq->line->pending_acks;
  }
  return notification;
}

void irq_release(struct irq* irq) {
  struct irq_line* state = irq->line;
  struct notification* notification = NULL;
  bool last = false;
  bool enabled = spin_lock_irqsave(&state->lock);
  if (--irq->references == 0) {
    last = true;
    notification = disconnect(irq);
    for (struct irq** link = &state->owners; *link != NULL;
         link = &(*link)->next) {
      if (*link == irq) {
        *link = irq->next;
        break;
      }
    }
    update_line(state);
  }
  spin_unlock_irqrestore(&state->lock, enabled);
  if (notification != NULL) {
    notification_release(notification);
  }
  if (last) {
    budget_free(irq->budget, &irq_cache, irq);
  }
}

void irq_bind(struct irq* irq, struct notification* notification,
              uint64_t bits) {
  struct irq_line* state = irq->line;
  struct notification* previous;
  if (notification != NULL) {
    notification_retain(notification);
  }
  bool enabled = spin_lock_irqsave(&state->lock);
  if (notification == NULL) {
    previous = disconnect(irq);
    update_line(state);
  } else {
    previous = irq->notification;
    irq->notification = notification;
    irq->bits = bits;
  }
  spin_unlock_irqrestore(&state->lock, enabled);
  if (previous != NULL) {
    notification_release(previous);
  }
}

int irq_ack(struct irq* irq) {
  struct irq_line* state = irq->line;
  int result = SYS_ERR_INVALID_ARG;
  bool enabled = spin_lock_irqsave(&state->lock);
  if (irq->notification != NULL) {
    irq->enabled = true;
    if (irq->pending_ack) {
      irq->pending_ack = false;
      --state->pending_acks;
    }
    update_line(state);
    result = SYS_OK;
  }
  spin_unlock_irqrestore(&state->lock, enabled);
  return result;
}
