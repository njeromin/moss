#include "drivers.h"

#include <log.h>
#include <memory_range.h>
#include <syscall.h>
#include <common/cpio.h>
#include <pci/devices.h>
#include <pci/driver.h>
#include <program/program.h>

// A disk driver uses about 250 KiB, and more when its client reads replies slowly.
#define DRIVER_MEMORY_RESERVED (512 * 1024)
#define DRIVER_MEMORY_LIMIT (4 * 1024 * 1024)

struct driver {
  uint32_t id;
  const char* program;
  enum pci_device_kind kind;
};

static const struct driver drivers[] = {
    {0x10421af4, "virtioblkd", PCI_DEVICE_BLOCK},
    // The same, but it also supports drivers older than virtio 1.0.
    {0x10011af4, "virtioblkd", PCI_DEVICE_BLOCK},
    {0x10441af4, "virtiorngd", PCI_DEVICE_RNG},
    // The same, but it also supports drivers older than virtio 1.0.
    {0x10051af4, "virtiorngd", PCI_DEVICE_RNG},
    {0x10431af4, "virtioconsoled", PCI_DEVICE_CONSOLE},
    // The same, but it also supports drivers older than virtio 1.0.
    {0x10031af4, "virtioconsoled", PCI_DEVICE_CONSOLE},
};

static const void* initramfs;
static size_t initramfs_size;

int drivers_init(void) {
  return memory_range_map(CAP_SLOT_INITRAMFS, &initramfs, &initramfs_size);
}

const struct driver* driver_find(uint32_t id) {
  for (size_t i = 0; i < sizeof(drivers) / sizeof(drivers[0]); ++i) {
    if (drivers[i].id == id) {
      return &drivers[i];
    }
  }
  return NULL;
}

// Give the program a new capability, unless creating it failed.
static int give(const struct program* program, int err, uint32_t slot,
                uint32_t program_slot) {
  return err == SYS_OK ? program_give(program, slot, program_slot) : err;
}

static uint32_t requester_id(struct pci_function at) {
  return (at.bus << 8) | (at.device << 3) | at.function;
}

static int grant_device(const struct program* program, struct pci_function at,
                        const struct bar_windows* windows,
                        const struct bars* bars, uint32_t interrupt_line) {
  uint32_t slot = CAP_SLOT_NULL;
  int err = sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, requester_id(at), 64,
                                   program->vspace, CAP_SLOT_ANY, &slot);
  err = give(program, err, slot, PCI_DRIVER_SLOT_DMA);
  if (err == SYS_OK) {
    err = sys_irq_create(CAP_SLOT_IRQ_LINES, interrupt_line, IRQ_SHARED,
                         CAP_SLOT_ANY, &slot);
    err = give(program, err, slot, PCI_DRIVER_SLOT_IRQ);
  }
  if (err == SYS_OK) {
    err = sys_memory_range_slice(CAP_SLOT_PCI_CONFIG, config_offset(at),
                                 FRAME_SIZE, CAP_SLOT_ANY, &slot);
  }
  if (err == SYS_OK) {
    err = sys_cap_copy(slot, program->cnode, PCI_DRIVER_SLOT_CONFIG,
                       CAP_RIGHT_READ, NULL);
    sys_cap_delete(slot);
  }
  for (uint32_t i = 0; err == SYS_OK && i < BAR_COUNT; ++i) {
    if (bars->size[i] == 0) {
      continue;
    }
    const struct bar_window* window =
        bars->high[i] ? &windows->mem64 : &windows->mem32;
    // Every BAR has whole pages to itself.
    size_t size = bars->size[i] > FRAME_SIZE ? bars->size[i] : FRAME_SIZE;
    err = sys_memory_range_slice(window->slot,
                                 bars->address[i] - window->start, size,
                                 CAP_SLOT_ANY, &slot);
    err = give(program, err, slot, PCI_DRIVER_SLOT_BAR0 + i);
  }
  return err;
}

void driver_start(const struct driver* driver, struct pci_function at,
                  const struct bar_windows* windows, const struct bars* bars,
                  uint32_t interrupt_line) {
  uint32_t command = config_read(at, REG_COMMAND) & COMMAND_MASK;
  uint32_t client = CAP_SLOT_NULL;
  uint32_t server = CAP_SLOT_NULL;
  struct cpio_file file;
  struct program program;
  int err = SYS_ERR_NOT_FOUND;
  if (cpio_find(initramfs, initramfs_size, driver->program, &file) == 0) {
    err = program_load(file.data, file.size, DRIVER_MEMORY_RESERVED,
                       DRIVER_MEMORY_LIMIT, &program);
  }
  if (err == SYS_OK) {
    err = grant_device(&program, at, windows, bars, interrupt_line);
    if (err == SYS_OK) {
      err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &client, &server);
      err = give(&program, err, server, PCI_DRIVER_SLOT_CLIENT);
    }
    if (err == SYS_OK) {
      // The DMA context confines the device from here on.
      config_write(at, REG_COMMAND,
                   (command | COMMAND_BUS_MASTER) & ~COMMAND_NO_INTERRUPT);
      err = program_start(&program);
    } else {
      program_destroy(&program);
    }
  }
  if (err == SYS_OK) {
    const struct pci_device device = {.kind = driver->kind,
                                      .requester_id = requester_id(at)};
    err = sys_channel_write(PCID_SLOT_DEVICES, &device, sizeof(device), &client,
                            1);
    if (err != SYS_OK) {
      // Nobody can use the driver, which stops once its channel closes.
      sys_cap_delete(client);
      log_line("pcid: cannot announce %02x:%02x.%u (error -%u)", at.bus,
               at.device, at.function, (unsigned)-err);
    }
    return;
  }

  config_write(at, REG_COMMAND, command);
  sys_cap_delete(client);
  if (err == SYS_ERR_UNSUPPORTED) {
    log_line("pcid: %02x:%02x.%u is not used, as no IOMMU isolates it", at.bus,
             at.device, at.function);
  } else {
    log_line("pcid: cannot start %s for %02x:%02x.%u (error -%u)",
             driver->program, at.bus, at.device, at.function, (unsigned)-err);
  }
}
