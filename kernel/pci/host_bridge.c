#include <pci/host_bridge.h>

#include <common/endian.h>
#include <common/memory.h>
#include <core/console.h>
#include <firmware/device_tree.h>
#include <iommu/fdt.h>

#define _CONSOLE_LOG_SUBJECT "pci"

// The PCI bus binding fixes the size of child addresses and sizes.
#define PCI_ADDRESS_CELLS 3
#define PCI_SIZE_CELLS 2
#define PCI_SPACE(high_cell) (((high_cell) >> 24) & 3)
#define PCI_SPACE_MEMORY_32 2
#define PCI_SPACE_MEMORY_64 3

static struct pci_host_bridge host_bridge;

// Read the memory windows from <PCI address, CPU address, size> entries. Returns
// false if there are too many.
static bool read_windows(const struct fdt_device* device,
                         struct pci_host_bridge* bridge) {
  const void* data;
  size_t size;
  size_t cpu_cells = device->address_cells;
  size_t entry_size =
      (PCI_ADDRESS_CELLS + cpu_cells + PCI_SIZE_CELLS) * sizeof(uint32_t);
  if (fdt_get_property(device->dtb, &device->node, "ranges", &data, &size) !=
      0) {
    return true;
  }
  for (size_t offset = 0; size - offset >= entry_size; offset += entry_size) {
    const uint8_t* entry = (const uint8_t*)data + offset;
    const uint8_t* cpu = entry + PCI_ADDRESS_CELLS * sizeof(uint32_t);
    uint32_t space = PCI_SPACE(be32toh(entry));
    uint64_t bus_address = be64toh(entry + sizeof(uint32_t));
    struct memory_range window = {
        .phys = cpu_cells == 2 ? be64toh(cpu) : be32toh(cpu),
        .size = be64toh(cpu + cpu_cells * sizeof(uint32_t)),
    };
    if ((space != PCI_SPACE_MEMORY_32 && space != PCI_SPACE_MEMORY_64) ||
        window.size == 0) {
      continue;
    }
    if (bridge->window_count == PCI_MAX_WINDOWS) {
      return false;
    }
    bridge->windows[bridge->window_count++] =
        (struct dma_reserved_range){.start = bus_address, .size = window.size};
    if (space == PCI_SPACE_MEMORY_32 && bridge->memory.size == 0 &&
        window.phys == bus_address && memory_range_is_device(window)) {
      bridge->memory = window;
    } else if (space == PCI_SPACE_MEMORY_64 && bridge->memory64.size == 0 &&
               window.phys == bus_address && memory_range_is_device(window)) {
      bridge->memory64 = window;
    }
  }
  return true;
}

// Fill in host_bridge. Returns NULL on success or the reason for ignoring it.
static const char* read_bridge(const struct fdt_device* device) {
  const void* data;
  size_t size;
  if (fdt_get_property(device->dtb, &device->node, "bus-range", &data, &size) ==
          0 &&
      (size != 2 * sizeof(uint32_t) || be32toh(data) != 0)) {
    return "its buses do not start at zero";
  }
  host_bridge.config =
      (struct memory_range){.phys = device->regs, .size = device->regs_size};
  if (!memory_range_is_device(host_bridge.config)) {
    return "invalid configuration space";
  }
  if (!read_windows(device, &host_bridge)) {
    return "too many memory windows";
  }
  host_bridge.dtb = device->dtb;
  host_bridge.node = device->node;
  host_bridge.dma_coherent =
      fdt_get_property(device->dtb, &device->node, "dma-coherent", &data,
                       &size) == 0;
  return NULL;
}

static void visit(const struct fdt_device* device, void* context) {
  bool* found = context;
  const char* problem = "only one is supported";
  if (!*found) {
    memory_set(&host_bridge, 0, sizeof(host_bridge));
    problem = read_bridge(device);
  }
  if (problem != NULL) {
    console_log(_CONSOLE_LOG_SUBJECT, "Ignoring host bridge at 0x%zx: %s.\n",
                (size_t)device->regs, problem);
    return;
  }
  *found = true;
  if (host_bridge.memory.size == 0) {
    console_log(_CONSOLE_LOG_SUBJECT,
                "Host bridge has no usable 32-bit memory window.\n");
  }
}

const struct pci_host_bridge*
pci_find_host_bridge(const struct device_discovery_info* discovery) {
  bool found = false;
  device_tree_for_each(discovery, "pci-host-ecam-generic", visit, &found);
  return found ? &host_bridge : NULL;
}

enum dma_result pci_create_dma_ctx(const struct pci_host_bridge* bridge,
                                   uint16_t requester_id,
                                   dma_addr_t address_mask,
                                   struct memory_budget* budget,
                                   struct dma_ctx** out) {
  struct iommu_endpoint endpoint;
  if (iommu_fdt_pci_endpoint(bridge->dtb, &bridge->node, requester_id,
                             &endpoint) != IOMMU_FDT_TRANSLATED) {
    return DMA_ERROR_UNSUPPORTED;
  }
  struct dma_device_config config = {
      .budget = budget,
      .address_mask = address_mask,
      .coherent = bridge->dma_coherent,
      .iommu = &endpoint,
      .reserved = bridge->windows,
      .reserved_count = bridge->window_count,
  };
  return dma_ctx_create(&config, out);
}
