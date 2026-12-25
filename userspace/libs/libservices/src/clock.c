#include <services/clock.h>

#include <stddef.h>
#include <syscall.h>
#include <program/program.h>

#define DRIVER_MEMORY_LIMIT MEMORY_UNLIMITED

const char* clock_find(const void* dtb, struct fdt_device* device) {
  static const struct {
    const char* compatible;
    const char* driver;
  } clocks[] = {
      {"google,goldfish-rtc", "goldfishrtcd"},
  };
  for (size_t i = 0; i < sizeof(clocks) / sizeof(clocks[0]); ++i) {
    if (fdt_find_device(dtb, clocks[i].compatible, device) == 0) {
      return clocks[i].driver;
    }
  }
  return NULL;
}

static int grant_driver(const struct program* program,
                        const struct fdt_device* device, uint32_t page) {
  if (device->regs % FRAME_SIZE != 0 || device->regs_size > FRAME_SIZE) {
    return SYS_ERR_UNSUPPORTED;
  }
  uint32_t registers;
  int err = sys_device_range_create(CAP_SLOT_DEVICE_MEMORY, device->regs,
                                    FRAME_SIZE, CAP_SLOT_ANY, &registers);
  if (err == SYS_OK) {
    err = program_give(program, registers, CLOCK_DRIVER_SLOT_REGISTERS);
  }
  return err == SYS_OK ? program_grant(program, page, CLOCK_DRIVER_SLOT_PAGE)
                       : err;
}

int clock_start(const struct fdt_device* device, const struct cpio_file* driver,
                uint32_t* page) {
  int err = sys_frame_alloc(1, CAP_SLOT_ANY, page);
  if (err != SYS_OK) {
    return err;
  }
  struct program program;
  err = program_load(driver->data, driver->size, 0, DRIVER_MEMORY_LIMIT,
                     &program);
  if (err == SYS_OK) {
    err = grant_driver(&program, device, *page);
    if (err == SYS_OK) {
      err = program_start(&program);
    } else {
      program_destroy(&program);
    }
  }
  if (err != SYS_OK) {
    sys_cap_delete(*page);
  }
  return err;
}
