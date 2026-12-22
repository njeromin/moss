#include <common/fdt_pci.h>

#include <stddef.h>
#include <common/endian.h>

// A PCI address is three cells, of which the first holds the device number. It
// is followed by one cell with the pin.
#define PIN_CELL 3
#define SPECIFIER_CELLS 4
#define DEVICE_SHIFT 11
#define MAX_PARENT_CELLS 8

struct map {
  const void* dtb;
  const uint8_t* data;
  size_t cells;
  size_t next;
};

struct entry {
  uint32_t specifier[SPECIFIER_CELLS];
  uint32_t line;
};

static uint32_t cell(const void* data, size_t index) {
  return be32toh((const uint8_t*)data + index * sizeof(uint32_t));
}

static int open_map(const void* dtb, const struct fdt_node* bridge,
                    struct map* map) {
  const void* data;
  size_t size;
  if (fdt_get_property(dtb, bridge, "interrupt-map", &data, &size) != 0 ||
      size % sizeof(uint32_t) != 0) {
    return -1;
  }
  *map = (struct map){.dtb = dtb, .data = data, .cells = size / 4};
  return 0;
}

// Read the next entry: the device's specifier, then its interrupt controller's
// phandle, address and specifier. Fails at the end or if the map is malformed.
static int next_entry(struct map* map, struct entry* entry) {
  size_t left = map->cells - map->next;
  if (left < SPECIFIER_CELLS + 1) {
    return -1;
  }
  for (size_t i = 0; i < SPECIFIER_CELLS; ++i) {
    entry->specifier[i] = cell(map->data, map->next + i);
  }
  struct fdt_node parent;
  uint32_t address_cells = 0;
  uint32_t interrupt_cells;
  if (fdt_find_phandle(map->dtb, cell(map->data, map->next + SPECIFIER_CELLS),
                       &parent) != 0 ||
      fdt_property_u32(map->dtb, &parent, "#interrupt-cells",
                       &interrupt_cells) != 0) {
    return -1;
  }
  fdt_property_u32(map->dtb, &parent, "#address-cells", &address_cells);
  if (address_cells > MAX_PARENT_CELLS || interrupt_cells == 0 ||
      interrupt_cells > MAX_PARENT_CELLS ||
      left < SPECIFIER_CELLS + 1 + address_cells + interrupt_cells) {
    return -1;
  }
  map->next += SPECIFIER_CELLS + 1 + address_cells;
  // Any further cells describe the trigger type.
  entry->line = cell(map->data, map->next);
  map->next += interrupt_cells;
  return 0;
}

int fdt_pci_interrupt_line(const void* dtb, const struct fdt_node* bridge,
                           unsigned device, unsigned pin, uint32_t* line) {
  struct map map;
  const void* mask;
  size_t mask_size;
  if (open_map(dtb, bridge, &map) != 0 ||
      fdt_get_property(dtb, bridge, "interrupt-map-mask", &mask, &mask_size) !=
          0 ||
      mask_size != SPECIFIER_CELLS * sizeof(uint32_t)) {
    return -1;
  }
  uint32_t wanted[SPECIFIER_CELLS] = {(uint32_t)device << DEVICE_SHIFT};
  wanted[PIN_CELL] = pin;

  struct entry entry;
  while (next_entry(&map, &entry) == 0) {
    size_t matched = 0;
    while (matched < SPECIFIER_CELLS &&
           ((wanted[matched] ^ entry.specifier[matched]) &
            cell(mask, matched)) == 0) {
      ++matched;
    }
    if (matched == SPECIFIER_CELLS) {
      *line = entry.line;
      return 0;
    }
  }
  return -1;
}

int fdt_pci_interrupt_range(const void* dtb, const struct fdt_node* bridge,
                            uint32_t* first, uint32_t* count) {
  struct map map;
  struct entry entry;
  if (open_map(dtb, bridge, &map) != 0 || next_entry(&map, &entry) != 0) {
    return -1;
  }
  uint32_t lowest = entry.line;
  uint32_t highest = entry.line;
  while (next_entry(&map, &entry) == 0) {
    lowest = entry.line < lowest ? entry.line : lowest;
    highest = entry.line > highest ? entry.line : highest;
  }
  *first = lowest;
  *count = highest - lowest + 1;
  return 0;
}
