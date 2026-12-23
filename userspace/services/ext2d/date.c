#include "date.h"

#include <stddef.h>
#include <syscall.h>
#include <vm.h>
#include <fsd/daemon.h>
#include <program/clock.h>

static const struct clock_page* page;

void date_open(void) {
  void* address;
  if (vm_map(FSD_DAEMON_SLOT_CLOCK, 0, FRAME_SIZE, PROT_READ, &address) ==
      SYS_OK) {
    page = address;
  }
}

uint64_t date_now(void) {
  uint64_t offset = clock_page_offset(page);
  uint64_t now;
  return offset != 0 && sys_clock_get(&now) == SYS_OK ? now + offset : 0;
}
