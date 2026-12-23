#include <common/fdt_device.h>

#include <stdbool.h>
#include <stddef.h>
#include <common/endian.h>

#define MAX_BUS_DEPTH 8

struct search {
  const void* dtb;
  const char* compatible;
  fdt_device_fn visit;
  void* context;
};

// Register layout and reachability of the nodes directly below a bus.
struct bus {
  uint32_t address_cells;
  uint32_t size_cells;
  uint32_t interrupt_parent;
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

// Returns NULL on success or the reason why the device cannot be used.
static const char* read_registers(const struct bus* bus,
                                  struct fdt_device* device) {
  if (!node_enabled(device->dtb, &device->node)) {
    return "disabled";
  }
  if (!bus->identity) {
    return "its bus translates addresses";
  }
  const void* data;
  size_t size;
  if (bus->address_cells < 1 || bus->address_cells > 2 || bus->size_cells < 1 ||
      bus->size_cells > 2 ||
      fdt_get_property(device->dtb, &device->node, "reg", &data, &size) != 0 ||
      size < (bus->address_cells + bus->size_cells) * sizeof(uint32_t)) {
    return "unsupported register description";
  }
  const uint8_t* reg = data;
  device->regs = read_cells(reg, bus->address_cells);
  device->regs_size =
      read_cells(reg + bus->address_cells * sizeof(uint32_t), bus->size_cells);
  return NULL;
}

static void scan_children(const struct search* search,
                          const struct fdt_node* parent, bool identity,
                          uint32_t interrupt_parent, unsigned depth) {
  const void* dtb = search->dtb;
  struct fdt_node child;
  if (depth == MAX_BUS_DEPTH || fdt_first_child(dtb, parent, &child) != 0) {
    return;
  }
  // The device tree specification's defaults.
  struct bus bus = {.address_cells = 2,
                    .size_cells = 1,
                    .interrupt_parent = interrupt_parent,
                    .identity = identity};
  fdt_property_u32(dtb, parent, "#address-cells", &bus.address_cells);
  fdt_property_u32(dtb, parent, "#size-cells", &bus.size_cells);
  fdt_property_u32(dtb, parent, "interrupt-parent", &bus.interrupt_parent);

  do {
    if (fdt_is_compatible(dtb, &child, search->compatible)) {
      struct fdt_device device = {.dtb = dtb,
                                  .node = child,
                                  .address_cells = bus.address_cells,
                                  .interrupt_parent = bus.interrupt_parent};
      fdt_property_u32(dtb, &child, "interrupt-parent",
                       &device.interrupt_parent);
      const char* problem = read_registers(&bus, &device);
      search->visit(&device, problem, search->context);
      continue;
    }
    // An empty ranges property means that the child bus shares its parent's
    // addresses. Keep looking below other buses so that problems are reported.
    const void* ranges;
    size_t size;
    bool child_identity =
        identity &&
        fdt_get_property(dtb, &child, "ranges", &ranges, &size) == 0 &&
        size == 0;
    scan_children(search, &child, child_identity, bus.interrupt_parent,
                  depth + 1);
  } while (fdt_next_sibling(dtb, &child, &child) == 0);
}

void fdt_for_each_device(const void* dtb, const char* compatible,
                         fdt_device_fn visit, void* context) {
  const struct search search = {
      .dtb = dtb, .compatible = compatible, .visit = visit, .context = context};
  struct fdt_node root;
  if (fdt_root(dtb, &root) == 0) {
    scan_children(&search, &root, true, 0, 0);
  }
}

struct first {
  struct fdt_device* device;
  bool found;
};

static void take_first(const struct fdt_device* device, const char* problem,
                       void* context) {
  struct first* first = context;
  if (problem == NULL && !first->found) {
    first->found = true;
    first->device->dtb = device->dtb;
    first->device->node = device->node;
    first->device->regs = device->regs;
    first->device->regs_size = device->regs_size;
    first->device->address_cells = device->address_cells;
    first->device->interrupt_parent = device->interrupt_parent;
  }
}

int fdt_find_device(const void* dtb, const char* compatible,
                    struct fdt_device* device) {
  struct first first = {.device = device, .found = false};
  fdt_for_each_device(dtb, compatible, take_first, &first);
  return first.found ? 0 : -1;
}

int fdt_device_interrupt(const struct fdt_device* device, uint32_t* line) {
  // Each entry of interrupts-extended starts with the controller's phandle.
  const void* data;
  size_t size;
  size_t skip = sizeof(uint32_t);
  uint32_t parent;
  if (fdt_get_property(device->dtb, &device->node, "interrupts-extended", &data,
                       &size) == 0 &&
      size >= sizeof(uint32_t)) {
    parent = be32toh(data);
  } else if (fdt_get_property(device->dtb, &device->node, "interrupts", &data,
                              &size) == 0) {
    parent = device->interrupt_parent;
    skip = 0;
  } else {
    return -1;
  }
  struct fdt_node controller;
  uint32_t cells;
  if (fdt_find_phandle(device->dtb, parent, &controller) != 0 ||
      fdt_property_u32(device->dtb, &controller, "#interrupt-cells", &cells) !=
          0 ||
      cells == 0 || (size - skip) / sizeof(uint32_t) < cells) {
    return -1;
  }
  // Any further cells describe the trigger type.
  *line = be32toh((const uint8_t*)data + skip);
  return 0;
}
