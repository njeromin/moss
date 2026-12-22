#include <iommu/init.h>

#include <stdbool.h>
#include <arch/memory/layout.h>
#include <common/endian.h>
#include <common/fdt.h>
#include <core/console.h>
#include <iommu/driver.h>

#define _CONSOLE_LOG_SUBJECT "iommu"
#define MAX_BUS_DEPTH 8

// Drivers built into this kernel, ending with NULL.
static const struct iommu_fdt_driver* const drivers[] = {
#ifdef KERNEL_ARCH_RISCV64
    &riscv_iommu_fdt_driver,
#endif
    NULL,
};

// Register layout and reachability of the nodes directly below a bus.
struct bus {
  uint32_t address_cells;
  uint32_t size_cells;
  // Whether bus addresses are CPU physical addresses.
  bool identity;
};

static const struct iommu_fdt_driver* find_driver(const void* dtb,
                                                  const struct fdt_node* node) {
  for (size_t i = 0; drivers[i] != NULL; ++i) {
    if (fdt_is_compatible(dtb, node, drivers[i]->compatible)) {
      return drivers[i];
    }
  }
  return NULL;
}

static bool node_enabled(const void* dtb, const struct fdt_node* node) {
  const void* status;
  size_t size;
  return fdt_get_property(dtb, node, "status", &status, &size) != 0 ||
         fdt_property_string_is(dtb, node, "status", "okay") ||
         fdt_property_string_is(dtb, node, "status", "ok");
}

static uint64_t read_cells(const uint8_t* data, uint32_t cells) {
  return cells == 2 ? be64toh(data) : be32toh(data);
}

// Returns NULL on success or the reason for skipping the node.
static const char* probe_node(const void* dtb, const struct fdt_node* node,
                              const struct bus* bus,
                              const struct iommu_fdt_driver* driver) {
  if (!node_enabled(dtb, node)) {
    return "disabled";
  }
  if (!bus->identity) {
    return "its bus translates addresses";
  }
  uint32_t phandle;
  if (fdt_property_u32(dtb, node, "phandle", &phandle) != 0) {
    return "no phandle";
  }
  const void* data;
  size_t size;
  if (bus->address_cells < 1 || bus->address_cells > 2 || bus->size_cells < 1 ||
      bus->size_cells > 2 ||
      fdt_get_property(dtb, node, "reg", &data, &size) != 0 ||
      size < (bus->address_cells + bus->size_cells) * sizeof(uint32_t)) {
    return "unsupported register description";
  }
  const uint8_t* reg = data;
  driver->probe(
      phandle, read_cells(reg, bus->address_cells),
      read_cells(reg + bus->address_cells * sizeof(uint32_t), bus->size_cells));
  return NULL;
}

static void scan_children(const void* dtb, const struct fdt_node* parent,
                          bool identity, unsigned depth) {
  struct fdt_node child;
  if (depth == MAX_BUS_DEPTH || fdt_first_child(dtb, parent, &child) != 0) {
    return;
  }
  // The device tree specification's defaults.
  struct bus bus = {.address_cells = 2, .size_cells = 1, .identity = identity};
  fdt_property_u32(dtb, parent, "#address-cells", &bus.address_cells);
  fdt_property_u32(dtb, parent, "#size-cells", &bus.size_cells);

  do {
    const struct iommu_fdt_driver* driver = find_driver(dtb, &child);
    if (driver != NULL) {
      const char* reason = probe_node(dtb, &child, &bus, driver);
      if (reason != NULL) {
        console_log(_CONSOLE_LOG_SUBJECT, "Skipping %s node: %s.\n",
                    driver->compatible, reason);
      }
      continue;
    }
    // An empty ranges property means that the child bus shares its parent's
    // addresses. Keep looking below other buses so that skips are reported.
    const void* ranges;
    size_t size;
    bool child_identity =
        identity &&
        fdt_get_property(dtb, &child, "ranges", &ranges, &size) == 0 &&
        size == 0;
    scan_children(dtb, &child, child_identity, depth + 1);
  } while (fdt_next_sibling(dtb, &child, &child) == 0);
}

void iommu_init(const struct device_discovery_info* discovery) {
  if (discovery == NULL || discovery->dtb_phys == 0) {
    return;
  }
  const void* dtb = (const void*)arch_phys_to_virt(discovery->dtb_phys);
  struct fdt_node root;
  if (fdt_root(dtb, &root) == 0) {
    scan_children(dtb, &root, true, 0);
  }
}
