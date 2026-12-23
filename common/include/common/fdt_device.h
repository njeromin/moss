#pragma once

#include <stdint.h>
#include <common/fdt.h>

// Devices whose registers can be reached by the CPU.
struct fdt_device {
  const void* dtb;
  struct fdt_node node;
  // The first register range, as CPU physical addresses.
  uint64_t regs;
  uint64_t regs_size;
  // Cells in an address on the parent bus, as used by the ranges property.
  uint32_t address_cells;
  // Phandle of the interrupt controller for the interrupts property, or zero.
  uint32_t interrupt_parent;
};

// The problem is NULL, or else the reason why the device cannot be used. Only its
// node is valid in that case.
typedef void (*fdt_device_fn)(const struct fdt_device* device,
                              const char* problem, void* context);

// Visit every device whose compatible list contains the given string. The device
// tree must already have been validated.
void fdt_for_each_device(const void* dtb, const char* compatible,
                         fdt_device_fn visit, void* context);

// Find the first usable device whose compatible list contains the given string.
// Returns zero on success.
int fdt_find_device(const void* dtb, const char* compatible,
                    struct fdt_device* device);

// Find the first interrupt line of a device, numbered as by its interrupt
// controller. Returns zero on success.
int fdt_device_interrupt(const struct fdt_device* device, uint32_t* line);
