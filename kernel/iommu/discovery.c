#include <iommu/init.h>

#include <core/console.h>
#include <firmware/device_tree.h>
#include <iommu/driver.h>

#define _CONSOLE_LOG_SUBJECT "iommu"

// Drivers built into this kernel, ending with NULL.
static const struct iommu_fdt_driver* const drivers[] = {
#ifdef KERNEL_ARCH_RISCV64
    &riscv_iommu_fdt_driver,
#endif
    NULL,
};

static void probe(const void* dtb, const struct fdt_node* node,
                  phys_addr_t regs, size_t regs_size, void* context) {
  const struct iommu_fdt_driver* driver = context;
  // Devices refer to their IOMMU by phandle.
  uint32_t phandle;
  if (fdt_property_u32(dtb, node, "phandle", &phandle) != 0) {
    console_log(_CONSOLE_LOG_SUBJECT, "Skipping %s node: no phandle.\n",
                driver->compatible);
    return;
  }
  driver->probe(phandle, regs, regs_size);
}

void iommu_init(const struct device_discovery_info* discovery) {
  for (size_t i = 0; drivers[i] != NULL; ++i) {
    device_tree_for_each(discovery, drivers[i]->compatible, probe,
                         (void*)drivers[i]);
  }
}
