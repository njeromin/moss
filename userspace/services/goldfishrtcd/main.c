#include <io.h>
#include <log.h>
#include <stdint.h>
#include <syscall.h>
#include <vm.h>
#include <program/clock.h>
#include <services/clock.h>

// Reading the low half keeps the high half that belongs to it.
#define REG_TIME_LOW 0x00
#define REG_TIME_HIGH 0x04

int main(void) {
  void* registers;
  void* page;
  uint64_t now = 0;
  int err = vm_map(CLOCK_DRIVER_SLOT_REGISTERS, 0, MAP_TO_END, PROT_READ,
                   &registers);
  if (err == SYS_OK) {
    err = vm_map(CLOCK_DRIVER_SLOT_PAGE, 0, FRAME_SIZE, PROT_READ | PROT_WRITE,
                 &page);
  }
  if (err == SYS_OK) {
    err = sys_clock_get(&now);
  }
  if (err != SYS_OK) {
    log_line("goldfishrtcd: stopped (error -%u)", (unsigned)-err);
    return 1;
  }
  const volatile uint8_t* regs = registers;
  uint64_t date = io_read32(regs + REG_TIME_LOW);
  io_fence();
  date |= (uint64_t)io_read32(regs + REG_TIME_HIGH) << 32;
  // Nanoseconds since 1970.
  clock_page_set(page, date - now);
  return 0;
}
