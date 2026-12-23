#include "device_range_test.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <common/fdt_device.h>

static int create_range(uint64_t address, uint64_t size, uint32_t* slot) {
  return sys_device_range_create(CAP_SLOT_DEVICE_MEMORY, address, size,
                                 CAP_SLOT_ANY, slot);
}

int device_range_test(const void* dtb) {
  uint32_t slot;
  if (create_range(0, 0, &slot) != SYS_ERR_INVALID_ARG ||
      create_range(1, FRAME_SIZE, &slot) != SYS_ERR_INVALID_ARG ||
      create_range(0, 1, &slot) != SYS_ERR_INVALID_ARG ||
      create_range(UINT64_MAX - FRAME_SIZE + 1, FRAME_SIZE, &slot) !=
          SYS_ERR_INVALID_ARG ||
      // The page tables would drop the upper bits.
      create_range(1ULL << 56, FRAME_SIZE, &slot) != SYS_ERR_INVALID_ARG ||
      create_range(1ULL << 36, 1ULL << 56, &slot) != SYS_ERR_INVALID_ARG ||
      sys_device_range_create(CAP_SLOT_DEVICE_TREE, 0, FRAME_SIZE, CAP_SLOT_ANY,
                              &slot) != SYS_ERR_INVALID_CAP) {
    return 1;
  }
  // No range may contain any RAM.
  struct fdt_node root;
  struct fdt_node node;
  bool found_ram = false;
  if (fdt_root(dtb, &root) != 0 || fdt_first_child(dtb, &root, &node) != 0) {
    return 2;
  }
  do {
    uint64_t start;
    const void* reg;
    size_t reg_size;
    if (!fdt_property_string_is(dtb, &node, "device_type", "memory") ||
        fdt_get_property(dtb, &node, "reg", &reg, &reg_size) != 0 ||
        reg_size < sizeof(uint64_t)) {
      continue;
    }
    start = 0;
    for (size_t i = 0; i < sizeof(start); ++i) {
      start = start << 8 | ((const uint8_t*)reg)[i];
    }
    found_ram = true;
    if (create_range(start, FRAME_SIZE, &slot) != SYS_ERR_INVALID_ARG ||
        create_range(start - FRAME_SIZE, 2 * FRAME_SIZE, &slot) !=
            SYS_ERR_INVALID_ARG ||
        create_range(start + (64 << 20), FRAME_SIZE, &slot) !=
            SYS_ERR_INVALID_ARG) {
      return 3;
    }
  } while (fdt_next_sibling(dtb, &node, &node) == 0);
  if (!found_ram) {
    return 4;
  }
  // Nor anything which the kernel uses.
  struct fdt_device plic;
  if (fdt_find_device(dtb, "sifive,plic-1.0.0", &plic) == 0 &&
      (create_range(plic.regs, FRAME_SIZE, &slot) != SYS_ERR_BUSY ||
       create_range(plic.regs + plic.regs_size - FRAME_SIZE, 2 * FRAME_SIZE,
                    &slot) != SYS_ERR_BUSY ||
       create_range(plic.regs - FRAME_SIZE, 2 * FRAME_SIZE, &slot) !=
           SYS_ERR_BUSY)) {
    return 5;
  }
  return 0;
}
