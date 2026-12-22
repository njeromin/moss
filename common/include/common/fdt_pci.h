#pragma once

#include <stdint.h>
#include <common/fdt.h>

// Wired interrupts of PCI devices, from a host bridge's interrupt-map. Lines are
// numbered as by the interrupt controller they are connected to. These return
// zero on success.

// Find the line for a pin (1 for INTA to 4 for INTD) of a device on the root bus.
int fdt_pci_interrupt_line(const void* dtb, const struct fdt_node* bridge,
                           unsigned device, unsigned pin, uint32_t* line);

// Find the smallest range containing all of the bridge's lines.
int fdt_pci_interrupt_range(const void* dtb, const struct fdt_node* bridge,
                            uint32_t* first, uint32_t* count);
