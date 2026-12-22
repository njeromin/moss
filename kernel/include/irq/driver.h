#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <arch/cpu.h>
#include <firmware/device_tree.h>

// Lines are numbered from 1 to line_count, as in firmware's descriptions.
struct irq_controller {
  const struct irq_controller_ops* ops;
  uint32_t line_count;
};

// All of these may be called with interrupts disabled, and must not allocate.
struct irq_controller_ops {
  // Stop or allow delivery of a line. Every line starts masked.
  void (*mask)(uint32_t line);
  void (*unmask)(uint32_t line);
  // Take the next pending line on this CPU, or return zero if there is none. The
  // line cannot be delivered again until it is completed.
  uint32_t (*claim)(void);
  // Finish a claimed line. May be called on any CPU, before or after masking.
  void (*complete)(uint32_t line);
};

// A hardware driver matched against device tree nodes.
struct irq_fdt_driver {
  const char* compatible;
  // Start the controller with every line masked and delivered to the boot CPU,
  // which is the caller, and register it. On failure, log the reason.
  void (*probe)(const struct device_tree_device* device,
                cpu_hardware_id_t boot_cpu);
};

// Only one controller is supported. Returns false if memory runs out.
bool irq_controller_register(const struct irq_controller* controller);

extern const struct irq_fdt_driver plic_fdt_driver;
extern const struct irq_fdt_driver plic_legacy_fdt_driver;
