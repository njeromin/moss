#include <services/serial.h>

#include <stddef.h>
#include <syscall.h>
#include <common/fdt_device.h>
#include <program/program.h>
#include <serial/driver.h>

#define DRIVER_MEMORY_RESERVED (256 * 1024)
#define DRIVER_MEMORY_LIMIT (1024 * 1024)

static int create_range(uint64_t address, uint64_t size, uint32_t* slot) {
  return sys_device_range_create(CAP_SLOT_DEVICE_MEMORY, address, size,
                                 CAP_SLOT_ANY, slot);
}

// Give the program a new capability, unless creating it failed.
static int give(const struct program* program, int err, uint32_t slot,
                uint32_t program_slot) {
  return err == SYS_OK ? program_give(program, slot, program_slot) : err;
}

static int give_control(const struct program* program,
                        const struct serial_setup* setup, uint32_t* control) {
  uint32_t program_end;
  int err =
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, control, &program_end);
  if (err != SYS_OK) {
    return err;
  }
  err = program_give(program, program_end, SERIAL_DRIVER_SLOT_CONTROL);
  if (err == SYS_OK) {
    err = sys_channel_write(*control, setup, sizeof(*setup), NULL, 0);
  }
  if (err != SYS_OK) {
    sys_cap_delete(*control);
  }
  return err;
}

static int grant_driver(const struct program* program,
                        const struct fdt_device* device, uint32_t line,
                        uint32_t* control) {
  struct serial_setup setup = {
      .offset = (uint32_t)(device->regs % FRAME_SIZE),
      .register_shift = 0,
      .register_width = 1,
  };
  fdt_property_u32(device->dtb, &device->node, "reg-shift",
                   &setup.register_shift);
  fdt_property_u32(device->dtb, &device->node, "reg-io-width",
                   &setup.register_width);
  if (device->regs_size > UINT32_MAX) {
    return SYS_ERR_UNSUPPORTED;
  }
  uint64_t size = (setup.offset + device->regs_size + FRAME_SIZE - 1) /
                  FRAME_SIZE * FRAME_SIZE;
  uint32_t slot = CAP_SLOT_NULL;
  int err = create_range(device->regs - setup.offset, size, &slot);
  err = give(program, err, slot, SERIAL_DRIVER_SLOT_REGISTERS);
  if (err == SYS_OK) {
    err = sys_irq_create(CAP_SLOT_IRQ_LINES, line, 0, CAP_SLOT_ANY, &slot);
    err = give(program, err, slot, SERIAL_DRIVER_SLOT_IRQ);
  }
  return err == SYS_OK ? give_control(program, &setup, control) : err;
}

int serial_start_device(const struct fdt_device* device,
                        const struct cpio_file* driver, uint32_t* control) {
  uint32_t line;
  if (fdt_device_interrupt(device, &line) != 0) {
    return SYS_ERR_NOT_FOUND;
  }
  struct program program;
  int err = program_load(driver->data, driver->size, DRIVER_MEMORY_RESERVED,
                         DRIVER_MEMORY_LIMIT, &program);
  if (err != SYS_OK) {
    return err;
  }
  err = grant_driver(&program, device, line, control);
  if (err != SYS_OK) {
    program_destroy(&program);
    return err;
  }
  err = program_start(&program);
  if (err != SYS_OK) {
    sys_cap_delete(*control);
  }
  return err;
}

int serial_start(const void* dtb, const struct cpio_file* driver,
                 uint32_t* control) {
  struct fdt_device device;
  if (fdt_find_device(dtb, "ns16550a", &device) != 0) {
    return SYS_ERR_NOT_FOUND;
  }
  return serial_start_device(&device, driver, control);
}

int serial_connect(uint32_t control, uint32_t* channel) {
  uint32_t server;
  int err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, channel, &server);
  if (err != SYS_OK) {
    return err;
  }
  err = sys_channel_write(control, NULL, 0, &server, 1);
  if (err != SYS_OK) {
    sys_cap_delete(server);
    sys_cap_delete(*channel);
  }
  return err;
}
