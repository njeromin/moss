#pragma once

#include <stdint.h>
#include <common/fdt.h>
#include <iommu/iommu.h>

enum iommu_fdt_result {
  // The device is behind an IOMMU. The endpoint's iommu is NULL if that IOMMU is
  // not usable, in which case the device must not be used for DMA.
  IOMMU_FDT_TRANSLATED = 0,
  // The device accesses memory directly.
  IOMMU_FDT_DIRECT = 1,
  IOMMU_FDT_INVALID = -1,
};

// Resolve a PCI requester ID using the host bridge's iommu-map property. The
// device tree must already have been validated.
enum iommu_fdt_result iommu_fdt_pci_endpoint(const void* dtb,
                                             const struct fdt_node* bridge,
                                             uint16_t requester_id,
                                             struct iommu_endpoint* out);
