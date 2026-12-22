#include <irq/irq.h>

#include <stddef.h>
#include <arch/memory/layout.h>
#include <common/memory.h>
#include <common/syscall.h>
#include <core/console.h>
#include <core/panic.h>
#include <memory/pmm.h>
#include <sync/spinlock.h>
#include <irq/driver.h>

#define _CONSOLE_LOG_SUBJECT "irq"

struct irq {
  struct spinlock lock;
  uint32_t line;
  size_t references;  // Zero if nobody owns the line.
  // Claimed but not completed. The controller will not deliver the line again
  // until its owner acknowledges it. Completing it earlier would make a device
  // which is still asserting its line interrupt a second time.
  bool in_service;
  struct notification* notification;
  uint64_t bits;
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
static struct irq* irqs;  // Indexed by line. Entry zero is unused.

struct probe_context {
  const struct irq_fdt_driver* driver;
  cpu_hardware_id_t boot_cpu;
};

static void probe(const struct device_tree_device* device, void* context) {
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
  size_t size = ((size_t)new_controller->line_count + 1) * sizeof(struct irq);
  uintptr_t phys;
  if (irqs != NULL || pmm_alloc(align_up(size, PMM_FRAME_SIZE) / PMM_FRAME_SIZE,
                                &phys) != PMM_OK) {
    return false;
  }
  struct irq* table = (struct irq*)arch_phys_to_virt(phys);
  memory_set(table, 0, size);
  for (uint32_t line = 0; line <= new_controller->line_count; ++line) {
    spinlock_init(&table[line].lock);
    table[line].line = line;
  }
  controller = *new_controller;
  irqs = table;
  return true;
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
    struct irq* irq = &irqs[line];
    bool enabled = spin_lock_irqsave(&irq->lock);
    // The owner may have gone since the line was claimed.
    bool owned = irq->notification != NULL;
    if (owned) {
      irq->in_service = true;
      notification_signal(irq->notification, irq->bits);
    } else {
      controller.ops->mask(line);
      controller.ops->complete(line);
    }
    spin_unlock_irqrestore(&irq->lock, enabled);
    if (!owned) {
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

int irq_create(struct irq_range range, uint32_t line, struct irq** out) {
  if (!irq_range_slice(range, line, 1, &range)) {
    return SYS_ERR_INVALID_ARG;
  }
  struct irq* irq = &irqs[line];
  bool enabled = spin_lock_irqsave(&irq->lock);
  bool busy = irq->references != 0;
  if (!busy) {
    irq->references = 1;
  }
  spin_unlock_irqrestore(&irq->lock, enabled);
  if (busy) {
    return SYS_ERR_BUSY;
  }
  *out = irq;
  return SYS_OK;
}

void irq_retain(struct irq* irq) {
  bool enabled = spin_lock_irqsave(&irq->lock);
  ++irq->references;
  spin_unlock_irqrestore(&irq->lock, enabled);
}

// Mask the line and remove its binding, returning the notification for the
// caller to release once the lock is dropped.
static struct notification* disconnect(struct irq* irq) {
  struct notification* notification = irq->notification;
  controller.ops->mask(irq->line);
  // Otherwise the next owner's interrupts would never be delivered.
  if (irq->in_service) {
    controller.ops->complete(irq->line);
    irq->in_service = false;
  }
  irq->notification = NULL;
  irq->bits = 0;
  return notification;
}

void irq_release(struct irq* irq) {
  struct notification* notification = NULL;
  bool enabled = spin_lock_irqsave(&irq->lock);
  if (--irq->references == 0) {
    notification = disconnect(irq);
  }
  spin_unlock_irqrestore(&irq->lock, enabled);
  if (notification != NULL) {
    notification_release(notification);
  }
}

void irq_bind(struct irq* irq, struct notification* notification,
              uint64_t bits) {
  struct notification* previous;
  if (notification != NULL) {
    notification_retain(notification);
  }
  bool enabled = spin_lock_irqsave(&irq->lock);
  if (notification == NULL) {
    previous = disconnect(irq);
  } else {
    previous = irq->notification;
    irq->notification = notification;
    irq->bits = bits;
  }
  spin_unlock_irqrestore(&irq->lock, enabled);
  if (previous != NULL) {
    notification_release(previous);
  }
}

int irq_ack(struct irq* irq) {
  int result = SYS_ERR_INVALID_ARG;
  bool enabled = spin_lock_irqsave(&irq->lock);
  if (irq->notification != NULL) {
    if (irq->in_service) {
      irq->in_service = false;
      controller.ops->complete(irq->line);
    }
    controller.ops->unmask(irq->line);
    result = SYS_OK;
  }
  spin_unlock_irqrestore(&irq->lock, enabled);
  return result;
}
