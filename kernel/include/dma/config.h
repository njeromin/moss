#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <dma/direct.h>
#include <iommu/iommu.h>

// Device addresses which an IOMMU context must not allocate, such as PCI bridge
// windows and interrupt doorbells.
struct dma_reserved_range {
  dma_addr_t start;
  size_t size;
};

// Filled by trusted platform setup, not by a user driver.
struct dma_device_config {
  // Pays for the context and the tables which translate its addresses. May be NULL.
  struct memory_budget* budget;
  // A nonzero mask of contiguous low device-address bits.
  dma_addr_t address_mask;
  // True when the device participates in CPU cache coherence.
  bool coherent;
  // The device's IOMMU connection, or NULL when it accesses memory directly.
  // A device behind an IOMMU must never be described as direct.
  const struct iommu_endpoint* iommu;
  // Direct contexts only: physical-to-device address windows.
  const struct dma_range* ranges;
  size_t range_count;
  // IOMMU contexts only; may be empty.
  const struct dma_reserved_range* reserved;
  size_t reserved_count;
};
