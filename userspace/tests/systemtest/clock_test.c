#include "clock_test.h"

#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <vm.h>
#include <program/clock.h>
#include <services/clock.h>

#define MILLISECOND 1000000ULL
#define SECOND (1000 * MILLISECOND)
// 2020-01-01, which is before any date that the host could have.
#define PAST (1577836800 * SECOND)

int clock_test(const struct fdt_device* device,
               const struct cpio_file* driver) {
  uint32_t slot;
  uint32_t read_only;
  void* page;
  void* writable;
  if (clock_start(device, driver, &slot) != SYS_OK) {
    return 1;
  }
  // This is how programs get it.
  if (sys_cap_copy(slot, CAP_SLOT_CNODE, CAP_SLOT_ANY, CAP_RIGHT_READ,
                   &read_only) != SYS_OK ||
      vm_map(read_only, 0, FRAME_SIZE, PROT_READ, &page) != SYS_OK) {
    return 2;
  }
  if (vm_map(read_only, 0, FRAME_SIZE, PROT_READ | PROT_WRITE, &writable) !=
      SYS_ERR_RIGHTS) {
    return 3;
  }
  uint32_t never = 0;
  for (int i = 0; clock_page_offset(page) == 0; ++i) {
    if (i == 2000) {
      return 4;
    }
    sys_futex_wait(&never, 0, MILLISECOND);
  }
  uint64_t now;
  if (sys_clock_get(&now) != SYS_OK || now + clock_page_offset(page) < PAST) {
    return 5;
  }
  return vm_unmap(page, FRAME_SIZE) == SYS_OK &&
                 sys_cap_delete(read_only) == SYS_OK &&
                 sys_cap_delete(slot) == SYS_OK
             ? 0
             : 6;
}
