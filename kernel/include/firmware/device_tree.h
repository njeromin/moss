#pragma once

#include <stddef.h>
#include <arch/memory/paging.h>
#include <common/fdt.h>
#include <core/kmain.h>

struct device_tree_device {
  const void* dtb;
  struct fdt_node node;
  // The first register range, as CPU physical addresses.
  phys_addr_t regs;
  size_t regs_size;
  // Cells in an address on the parent bus, as used by the ranges property.
  uint32_t address_cells;
};

typedef void (*device_tree_visit_fn)(const struct device_tree_device* device,
                                     void* context);

// Visit every enabled device whose compatible list contains the given string.
// Devices without usable registers are logged and skipped. The device tree must
// already have been validated.
void device_tree_for_each(const struct device_discovery_info* discovery,
                          const char* compatible, device_tree_visit_fn visit,
                          void* context);
