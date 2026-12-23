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

// Hand over a new capability, so that this process does not keep it as well.
static int give(const struct program* program, int err, uint32_t slot,
                uint32_t program_slot) {
  if (err == SYS_OK) {
    err = program_grant(program, slot, program_slot);
    sys_cap_delete(slot);
  }
  return err;
}

static int give_setup(const struct program* program,
                      const struct serial_setup* setup) {
  uint32_t end;
  uint32_t program_end;
  int err =
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &program_end);
  if (err != SYS_OK) {
    return err;
  }
  err = sys_channel_write(end, setup, sizeof(*setup), NULL, 0);
  sys_cap_delete(end);
  if (err != SYS_OK) {
    sys_cap_delete(program_end);
  }
  return give(program, err, program_end, SERIAL_DRIVER_SLOT_SETUP);
}

static int grant_driver(const struct program* program,
                        const struct fdt_device* device, uint32_t line) {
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
    err = sys_irq_create(CAP_SLOT_IRQ_LINES, line, CAP_SLOT_ANY, &slot);
    err = give(program, err, slot, SERIAL_DRIVER_SLOT_IRQ);
  }
  return err == SYS_OK ? give_setup(program, &setup) : err;
}

int serial_start(const void* dtb, const struct cpio_file* driver,
                 uint32_t* channel) {
  struct fdt_device device;
  uint32_t line;
  if (fdt_find_device(dtb, "ns16550a", &device) != 0 ||
      fdt_device_interrupt(&device, &line) != 0) {
    return SYS_ERR_NOT_FOUND;
  }
  struct program program;
  int err = program_load(driver->data, driver->size, DRIVER_MEMORY_RESERVED,
                         DRIVER_MEMORY_LIMIT, &program);
  if (err != SYS_OK) {
    return err;
  }
  err = grant_driver(&program, &device, line);
  uint32_t client = CAP_SLOT_NULL;
  if (err == SYS_OK) {
    uint32_t server;
    err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &client, &server);
    err = give(&program, err, server, SERIAL_DRIVER_SLOT_CLIENT);
  }
  if (err == SYS_OK) {
    err = program_start(&program);
  } else {
    program_destroy(&program);
  }
  if (err != SYS_OK) {
    if (client != CAP_SLOT_NULL) {
      sys_cap_delete(client);
    }
    return err;
  }
  *channel = client;
  return SYS_OK;
}
