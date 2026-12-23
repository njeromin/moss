/* Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Icommon/include \
 tests/common/fdt_device_test.c common/fdt_device.c common/fdt.c \
 common/endian.c common/memory.c common/strings.c -o /tmp/fdt_device_test && \
 /tmp/fdt_device_test
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <common/fdt_device.h>

#define STRINGS_OFFSET 2048
#define CELLS(...)                                                             \
  (const uint32_t[]){__VA_ARGS__},                                             \
      sizeof((uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t)

// Writes a flattened device tree.
static _Alignas(8) unsigned char blob[4096];
static size_t at;
static size_t strings;

static void put(size_t offset, uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    blob[offset + (size_t)i] = (unsigned char)(value >> (24 - 8 * i));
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

static void end(void) {
  cell(FDT_END_NODE);
}

static void property_header(const char* name, size_t size) {
  cell(FDT_PROP);
  cell((uint32_t)size);
  cell((uint32_t)strings);
  strcpy((char*)blob + STRINGS_OFFSET + strings, name);
  strings += strlen(name) + 1;
}

static void text(const char* name, const char* value) {
  property_header(name, strlen(value) + 1);
  strcpy((char*)blob + at, value);
  at = (at + strlen(value) + 4) & ~(size_t)3;
}

static void cells(const char* name, const uint32_t* values, size_t count) {
  property_header(name, count * 4);
  for (size_t i = 0; i < count; ++i) {
    cell(values[i]);
  }
}

static void empty(const char* name) {
  property_header(name, 0);
}

static void controller(uint32_t phandle, uint32_t interrupt_cells) {
  begin("controller");
  cells("phandle", CELLS(phandle));
  cells("#interrupt-cells", CELLS(interrupt_cells));
  end();
}

struct found {
  struct fdt_device device;
  const char* problem;
};

static struct found found[16];
static size_t found_count;

static void visit(const struct fdt_device* device, const char* problem,
                  void* context) {
  assert(context == found);
  found[found_count++] = (struct found){*device, problem};
}

static void build(void) {
  at = sizeof(struct fdt_header) + 16;
  size_t start = at;
  begin("");
  cells("#address-cells", CELLS(2));
  cells("#size-cells", CELLS(2));
  cells("interrupt-parent", CELLS(1));
  controller(1, 1);
  controller(2, 2);

  begin("a");  // Inherits its interrupt controller.
  text("compatible", "wanted");
  cells("reg", CELLS(1, 0x2000, 0, 0x100));
  cells("interrupts", CELLS(10));
  end();
  begin("b");
  text("compatible", "wanted");
  text("status", "disabled");
  cells("reg", CELLS(0, 0x3000, 0, 0x100));
  end();
  begin("c");
  text("compatible", "other");
  end();

  begin("bus");  // Has the addresses of its parent, but not its cell sizes.
  empty("ranges");
  cells("#address-cells", CELLS(1));
  cells("#size-cells", CELLS(1));
  cells("interrupt-parent", CELLS(2));
  begin("d");
  text("compatible", "wanted");
  text("status", "okay");
  cells("reg", CELLS(0x4000, 0x200, 0x5000, 0x300));
  cells("interrupts", CELLS(11, 4));
  end();
  begin("e");  // Overrides it.
  text("compatible", "wanted");
  cells("reg", CELLS(0x6000, 0x200));
  cells("interrupt-parent", CELLS(1));
  cells("interrupts", CELLS(12));
  end();
  begin("f");
  text("compatible", "wanted");
  cells("reg", CELLS(0x7000, 0x200));
  cells("interrupts-extended", CELLS(1, 13, 2, 14, 4));
  end();
  begin("g");  // Too short for its controller.
  text("compatible", "wanted");
  cells("reg", CELLS(0x8000));
  cells("interrupts", CELLS(15));
  end();
  end();

  begin("translating");
  cells("ranges", CELLS(0, 0, 0x1000, 0x1000));
  begin("h");
  text("compatible", "wanted");
  cells("reg", CELLS(0, 0, 0x100));
  end();
  end();
  end();
  cell(FDT_END);
  assert(at < STRINGS_OFFSET && strings < sizeof(blob) - STRINGS_OFFSET);

  const uint32_t header[] = {
      0xd00dfeed,
      sizeof(blob),
      (uint32_t)start,
      STRINGS_OFFSET,
      sizeof(struct fdt_header),
      17,
      16,
      0,
      (uint32_t)strings,
      (uint32_t)(at - start),
  };
  for (size_t i = 0; i < sizeof(header) / sizeof(header[0]); ++i) {
    put(i * 4, header[i]);
  }
}

static void check(size_t index, uint64_t regs, uint64_t size, uint32_t line) {
  uint32_t actual = 0;
  assert(found[index].problem == NULL);
  assert(found[index].device.regs == regs);
  assert(found[index].device.regs_size == size);
  assert(fdt_device_interrupt(&found[index].device, &actual) == 0);
  assert(actual == line);
}

int main(void) {
  build();
  assert(fdt_check_full(blob, sizeof(blob)) == 0);
  fdt_for_each_device(blob, "wanted", visit, found);
  assert(found_count == 7);
  struct fdt_device first;
  assert(fdt_find_device(blob, "wanted", &first) == 0);
  assert(first.regs == 0x100002000 && first.interrupt_parent == 1);
  assert(fdt_find_device(blob, "other", &first) != 0);
  assert(fdt_find_device(blob, "missing", &first) != 0);
  uint32_t line;
  check(0, 0x100002000, 0x100, 10);
  assert(strcmp(found[1].problem, "disabled") == 0);
  assert(fdt_device_interrupt(&found[1].device, &line) != 0);
  check(2, 0x4000, 0x200, 11);
  check(3, 0x6000, 0x200, 12);
  check(4, 0x7000, 0x200, 13);
  assert(found[5].problem != NULL);
  assert(fdt_device_interrupt(&found[5].device, &line) != 0);
  assert(strcmp(found[6].problem, "its bus translates addresses") == 0);
  puts("fdt_device tests passed");
  return 0;
}
