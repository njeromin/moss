#pragma once

#include <common/fdt.h>
#include <core/panic.h>

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      kpanic("IOMMU test failed at %s:%d: %s\n", __FILE_NAME__, __LINE__,      \
             #condition);                                                      \
    }                                                                          \
  } while (0)

// Fixed by QEMU's virt machine.
#define IOMMU_REGS_PHYS 0x3010000

void iommu_device_test(const void* dtb, const struct fdt_node* bridge);
