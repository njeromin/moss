#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <arch/cpu.h>
#include <core/kmain.h>
#include <ipc/notification.h>
#include <proc/capabilities.h>

// Lines of the interrupt controller which the holder may take. A capability
// stores the whole range, so splitting ranges needs no allocation.
struct irq_range {
  uint32_t first;
  uint32_t count;  // Zero means that there is no range.
};

// One owned interrupt line.
struct irq;

// Find the machine's interrupt controller. Call once on the boot CPU, before
// starting any other. Without a usable controller there are no lines.
void irq_init(const struct device_discovery_info* discovery,
              cpu_hardware_id_t boot_cpu);

// Called by the architecture when the controller interrupts this CPU.
void irq_handle_external(void);

struct irq_range irq_all_lines(void);
struct capability irq_range_to_cap(struct irq_range range, uint8_t rights);
struct irq_range irq_range_from_cap(const struct capability* cap);
// Take part of a range, by line number. Fails if it is not entirely inside.
bool irq_range_slice(struct irq_range range, uint32_t first, uint32_t count,
                     struct irq_range* out);

struct memory_budget;

// Take a line, which starts masked. The caller owns one reference. Fails with
// SYS_ERR_BUSY if the line already has an owner, unless every owner uses
// IRQ_SHARED. Its record is charged to the budget.
int irq_create(struct memory_budget* budget, struct irq_range range,
               uint32_t line, uint32_t flags, struct irq** out);
void irq_retain(struct irq* irq);
// Dropping the last reference frees the handle, and masks the line if no
// enabled owner remains.
void irq_release(struct irq* irq);

// Set bits in a notification when the interrupt fires, replacing any previous
// binding. NULL only removes it, which also masks the line.
void irq_bind(struct irq* irq, struct notification* notification,
              uint64_t bits);

// Allow the interrupt to fire again, or for the first time. Fails with
// SYS_ERR_INVALID_ARG if it is not bound, as it would be lost.
int irq_ack(struct irq* irq);
