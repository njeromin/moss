#pragma once

#include <stddef.h>
#include <arch/memory/paging.h>
#include <common/fdt.h>
#include <core/kmain.h>

// Called for one device, with its first register range as a CPU physical range.
typedef void (*device_tree_visit_fn)(const void* dtb,
                                     const struct fdt_node* node,
                                     phys_addr_t regs, size_t regs_size,
                                     void* context);

// Visit every enabled device whose compatible list contains the given string.
// Devices without usable registers are logged and skipped. The device tree must
// already have been validated.
void device_tree_for_each(const struct device_discovery_info* discovery,
                          const char* compatible, device_tree_visit_fn visit,
                          void* context);
