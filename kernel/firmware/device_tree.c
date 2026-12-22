#include <firmware/device_tree.h>

#include <stdbool.h>
#include <arch/memory/layout.h>
#include <common/endian.h>
#include <core/console.h>

#define _CONSOLE_LOG_SUBJECT "device_tree"
#define MAX_BUS_DEPTH 8

struct search {
  const void* dtb;
  const char* compatible;
  device_tree_visit_fn visit;
  void* context;
};

// Register layout and reachability of the nodes directly below a bus.
struct bus {
  uint32_t address_cells;
  uint32_t size_cells;
  // Whether bus addresses are CPU physical addresses.
  bool identity;
};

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
static const char* visit_node(const struct search* search,
                              const struct fdt_node* node,
                              const struct bus* bus) {
  if (!node_enabled(search->dtb, node)) {
    return "disabled";
  }
  if (!bus->identity) {
    return "its bus translates addresses";
  }
  const void* data;
  size_t size;
  if (bus->address_cells < 1 || bus->address_cells > 2 || bus->size_cells < 1 ||
      bus->size_cells > 2 ||
      fdt_get_property(search->dtb, node, "reg", &data, &size) != 0 ||
      size < (bus->address_cells + bus->size_cells) * sizeof(uint32_t)) {
    return "unsupported register description";
  }
  const uint8_t* reg = data;
  const struct device_tree_device device = {
      .dtb = search->dtb,
      .node = *node,
      .regs = read_cells(reg, bus->address_cells),
      .regs_size = read_cells(reg + bus->address_cells * sizeof(uint32_t),
                              bus->size_cells),
      .address_cells = bus->address_cells,
  };
  search->visit(&device, search->context);
  return NULL;
}

static void scan_children(const struct search* search,
                          const struct fdt_node* parent, bool identity,
                          unsigned depth) {
  const void* dtb = search->dtb;
  struct fdt_node child;
  if (depth == MAX_BUS_DEPTH || fdt_first_child(dtb, parent, &child) != 0) {
    return;
  }
  // The device tree specification's defaults.
  struct bus bus = {.address_cells = 2, .size_cells = 1, .identity = identity};
  fdt_property_u32(dtb, parent, "#address-cells", &bus.address_cells);
  fdt_property_u32(dtb, parent, "#size-cells", &bus.size_cells);

  do {
    if (fdt_is_compatible(dtb, &child, search->compatible)) {
      const char* reason = visit_node(search, &child, &bus);
      if (reason != NULL) {
        console_log(_CONSOLE_LOG_SUBJECT, "Skipping %s node: %s.\n",
                    search->compatible, reason);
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
    scan_children(search, &child, child_identity, depth + 1);
  } while (fdt_next_sibling(dtb, &child, &child) == 0);
}

void device_tree_for_each(const struct device_discovery_info* discovery,
                          const char* compatible, device_tree_visit_fn visit,
                          void* context) {
  if (discovery == NULL || discovery->dtb_phys == 0) {
    return;
  }
  const struct search search = {
      .dtb = (const void*)arch_phys_to_virt(discovery->dtb_phys),
      .compatible = compatible,
      .visit = visit,
      .context = context,
  };
  struct fdt_node root;
  if (fdt_root(search.dtb, &root) == 0) {
    scan_children(&search, &root, true, 0);
  }
}
