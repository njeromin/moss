/* Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Icommon/include \
 tests/common/fdt_pci_test.c common/fdt_pci.c common/fdt.c common/endian.c \
 common/memory.c common/strings.c -o /tmp/fdt_pci_test && /tmp/fdt_pci_test
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>

#define STRINGS_OFFSET 2048

// Writes a flattened device tree.
static _Alignas(8) unsigned char blob[4096];
static size_t at;
static size_t strings;

static void put(size_t offset, uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    blob[offset + i] = (unsigned char)(value >> (24 - 8 * i));
  }
}

static void cell(uint32_t value) {
  put(at, value);
  at += 4;
}

static void begin(const char* name) {
  cell(FDT_BEGIN_NODE);
  strcpy((char*)blob + at, name);
  at = (at + strlen(name) + 4) & ~(size_t)3;
}

static void property(const char* name, const void* data, size_t size) {
  cell(FDT_PROP);
  cell((uint32_t)size);
  cell((uint32_t)strings);
  strcpy((char*)blob + STRINGS_OFFSET + strings, name);
  strings += strlen(name) + 1;
  memcpy(blob + at, data, size);
  at = (at + size + 3) & ~(size_t)3;
}

static void cells(const char* name, const uint32_t* values, size_t count) {
  unsigned char data[1024];
  size_t data_at = at;
  for (size_t i = 0; i < count; ++i) {
    put(at + i * 4, values[i]);
  }
  memcpy(data, blob + data_at, count * 4);
  property(name, data, count * 4);
}

static void controller(const char* name, uint32_t phandle,
                       uint32_t address_cells, uint32_t interrupt_cells) {
  begin(name);
  cells("phandle", &phandle, 1);
  if (address_cells != 0) {
    cells("#address-cells", &address_cells, 1);
  }
  cells("#interrupt-cells", &interrupt_cells, 1);
  cell(FDT_END_NODE);
}

static struct fdt_node build(const uint32_t* map, size_t count) {
  memset(blob, 0, sizeof(blob));
  at = 56;
  strings = 0;
  begin("");
  begin("soc");
  controller("plain", 5, 0, 1);
  controller("wide", 6, 2, 2);
  begin("pci");
  property("compatible", "other\0pci-host-ecam-generic", 28);
  cells("interrupt-map-mask", (const uint32_t[]){0x1800, 0, 0, 7}, 4);
  cells("interrupt-map", map, count);
  cell(FDT_END_NODE);
  cell(FDT_END_NODE);
  cell(FDT_END_NODE);
  cell(FDT_END);
  const uint32_t header[] = {
      0xd00dfeed, sizeof(blob), 56, STRINGS_OFFSET,    40,
      17,         16,           0,  (uint32_t)strings, (uint32_t)(at - 56)};
  for (size_t i = 0; i < 10; ++i) {
    put(i * 4, header[i]);
  }
  assert(fdt_check_full(blob, sizeof(blob)) == 0);
  struct fdt_node bridge;
  assert(fdt_find_compatible(blob, "pci-host-ecam-generic", &bridge) == 0);
  return bridge;
}

int main(void) {
  // Entries differ in length, depending on the controller they refer to.
  const uint32_t map[] = {
      0x0000, 0, 0, 1, 5, 32,            // Device 0, INTA.
      0x0000, 0, 0, 2, 6, 7,  7, 40, 4,  // Device 0, INTB.
      0x0800, 0, 0, 1, 5, 33,            // Device 1, INTA.
      0x1800, 0, 0, 4, 5, 30,            // Device 3, INTD.
  };
  const size_t count = sizeof(map) / sizeof(map[0]);
  struct fdt_node bridge = build(map, count);
  uint32_t line;
  uint32_t first;
  uint32_t lines;
  assert(fdt_pci_interrupt_line(blob, &bridge, 0, 1, &line) == 0 && line == 32);
  assert(fdt_pci_interrupt_line(blob, &bridge, 0, 2, &line) == 0 && line == 40);
  assert(fdt_pci_interrupt_line(blob, &bridge, 1, 1, &line) == 0 && line == 33);
  assert(fdt_pci_interrupt_line(blob, &bridge, 3, 4, &line) == 0 && line == 30);
  // The mask ignores the upper bits of the device number.
  assert(fdt_pci_interrupt_line(blob, &bridge, 5, 1, &line) == 0 && line == 33);
  assert(fdt_pci_interrupt_line(blob, &bridge, 1, 2, &line) != 0);
  assert(fdt_pci_interrupt_line(blob, &bridge, 2, 1, &line) != 0);
  assert(fdt_pci_interrupt_range(blob, &bridge, &first, &lines) == 0);
  assert(first == 30 && lines == 11);

  // Cut off entries are not used.
  bridge = build(map, count - 1);
  assert(fdt_pci_interrupt_line(blob, &bridge, 3, 4, &line) != 0);
  assert(fdt_pci_interrupt_line(blob, &bridge, 1, 1, &line) == 0 && line == 33);
  bridge = build(map, 0);
  assert(fdt_pci_interrupt_range(blob, &bridge, &first, &lines) != 0);

  // Neither is anything after an unknown controller.
  const uint32_t unknown[] = {0, 0, 0, 1, 9, 32, 0x0800, 0, 0, 1, 5, 33};
  bridge = build(unknown, 12);
  assert(fdt_pci_interrupt_line(blob, &bridge, 1, 1, &line) != 0);

  struct fdt_node node;
  assert(fdt_find_phandle(blob, 6, &node) == 0);
  assert(fdt_node_name_is(blob, &node, "wide"));
  assert(fdt_find_phandle(blob, 7, &node) != 0);
  assert(fdt_find_compatible(blob, "pci-host", &node) != 0);
  puts("PCI interrupt map tests passed.");
}
