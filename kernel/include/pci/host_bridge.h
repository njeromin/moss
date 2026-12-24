#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <common/fdt.h>
#include <core/kmain.h>
#include <memory/memory_range.h>
#include <dma/config.h>

#define PCI_MAX_WINDOWS 8

// What the userspace PCI service needs to drive a host bridge. The kernel does
// not access its registers or devices itself.
struct pci_host_bridge {
  // Configuration space, laid out as ECAM from bus zero.
  struct memory_range config;
  // Window for 32-bit memory BARs. BAR values equal CPU physical addresses. Has
  // size zero if there is none.
  struct memory_range memory;
  // Window for 64-bit memory BARs. BAR values equal CPU physical addresses. Has
  // size zero if there is none.
  struct memory_range memory64;

  // For resolving which IOMMU a device is behind.
  const void* dtb;
  struct fdt_node node;
  bool dma_coherent;
  // Every memory window, as bus addresses. The bridge may route an access to one
  // of these to another device, so DMA must not use them.
  struct dma_reserved_range windows[PCI_MAX_WINDOWS];
  size_t window_count;
};

// Find the first usable host bridge, which is never freed. Returns NULL if there
// is none. Call once, at boot.
const struct pci_host_bridge*
pci_find_host_bridge(const struct device_discovery_info* discovery);

// Create the DMA context of a device on this bridge. Fails with
// DMA_ERROR_UNSUPPORTED if it is not behind a working IOMMU, since the caller
// passes contexts to processes which must not reach all of memory, and with
// DMA_ERROR_BUSY if the device already has a context.
enum dma_result pci_create_dma_ctx(const struct pci_host_bridge* bridge,
                                   uint16_t requester_id,
                                   dma_addr_t address_mask,
                                   struct memory_budget* budget,
                                   struct dma_ctx** out);
