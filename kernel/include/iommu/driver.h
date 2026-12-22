#pragma once

#include <stddef.h>
#include <stdint.h>
#include <arch/memory/paging.h>

// A hardware driver matched against device tree nodes.
struct iommu_fdt_driver {
  const char* compatible;
  // Start one instance, given its first register range. On success, register it
  // with phandle as its firmware_id; on failure, log the reason.
  void (*probe)(uint32_t phandle, phys_addr_t regs, size_t regs_size);
};

extern const struct iommu_fdt_driver riscv_iommu_fdt_driver;
