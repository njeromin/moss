#include <log.h>
#include <memory_range.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <common/cpio.h>
#include <common/fdt.h>
#include <blk/client.h>
#include <fsd/client.h>
#include <program/console.h>
#include <program/program.h>
#include <serial/client.h>
#include <services/clock.h>
#include <services/filesystem.h>
#include <services/partitions.h>
#include <services/pci.h>
#include <services/serial.h>
#include "mounts.h"

// Enough to say what is wrong when other programs use up the memory.
#define SHELL_MEMORY_RESERVED (4 * 1024 * 1024)
#define RESTART_DELAY_NS 1000000000ULL

static const void* initramfs;
static size_t initramfs_size;

// Page which tells the date, if there is a clock.
static uint32_t date = CAP_SLOT_NULL;
// Channel to the RNG driver, if there is one.
static uint32_t rng = CAP_SLOT_NULL;

static bool find_program(const char* name, struct cpio_file* file) {
  if (cpio_find(initramfs, initramfs_size, name, file) != 0) {
    log_line("initd: cannot find %s", name);
    return false;
  }
  return true;
}

// Use the filesystem on a partition, if it has one. The channel can also be to a whole
// disk. Takes it over.
static void use_partition(uint32_t number, uint32_t disk) {
  const char* name;
  struct cpio_file driver;
  int status = filesystem_find(disk, &name);
  if (status != BLK_OK) {
    log_line("initd: cannot read partition %u (error -%u)", number,
             (unsigned)-status);
  } else if (name == NULL && number == BLK_WHOLE_DISK) {
    log_line("initd: disk has no known filesystem");
  } else if (name == NULL) {
    log_line("initd: partition %u has no known filesystem", number);
  }
  if (status != BLK_OK || name == NULL || !find_program(name, &driver)) {
    sys_cap_delete(disk);
    return;
  }
  uint32_t channel;
  int err = filesystem_start(disk, date, &driver, &channel);
  if (err != SYS_OK) {
    log_line("initd: cannot start %s (error -%u)", name, (unsigned)-err);
    return;
  }
  // This also waits until the driver is ready, or has given up.
  struct fsd_attr attr;
  if (fsd_client_stat(channel, &attr) != FSD_SUCCESS) {
    fsd_client_close(channel);  // The driver has said why.
  } else {
    mounts_add(channel);
  }
}

static void use_disk(uint32_t disk) {
  struct blk_info info;
  int status = blk_get_info(disk, &info);
  if (status != BLK_OK) {
    log_line("initd: disk is not available (error -%u)", (unsigned)-status);
    sys_cap_delete(disk);
    return;
  }
  log_line("initd: disk has %u sectors", (unsigned)info.sectors);
  struct cpio_file partd;
  if (!find_program("partd", &partd)) {
    sys_cap_delete(disk);
    return;
  }
  uint32_t partitions;
  int err = partitions_start(disk, &partd, &partitions);
  if (err != SYS_OK) {
    log_line("initd: cannot start partd (error -%u)", (unsigned)-err);
    return;
  }
  struct blk_partition partition;
  uint32_t channel;
  while (partitions_next(partitions, &partition, &channel)) {
    use_partition(partition.number, channel);
  }
}

static void use_pci(const void* dtb) {
  struct cpio_file pcid;
  if (!find_program("pcid", &pcid)) {
    return;
  }
  uint32_t devices;
  int err = pci_start(dtb, &pcid, &devices);
  if (err != SYS_OK) {
    if (err != SYS_ERR_NOT_FOUND) {
      log_line("initd: cannot start pcid (error -%u)", (unsigned)-err);
    }
    return;
  }
  struct pci_device device;
  uint32_t channel;
  while (pci_next_device(devices, &device, &channel)) {
    if (device.kind == PCI_DEVICE_BLOCK) {
      use_disk(channel);
    } else if (device.kind == PCI_DEVICE_RNG) {
      log_line("initd: found rng device (%04x)", device.requester_id);
      if (rng == CAP_SLOT_NULL) {
        rng = channel;
      } else {
        sys_cap_delete(channel);
      }
    } else {
      sys_cap_delete(channel);
    }
  }
}

static void use_clock(const void* dtb) {
  struct fdt_device device;
  struct cpio_file driver;
  const char* name = clock_find(dtb, &device);
  if (name == NULL || !find_program(name, &driver)) {
    return;
  }
  int err = clock_start(&device, &driver, &date);
  if (err != SYS_OK) {
    log_line("initd: cannot start %s (error -%u)", name, (unsigned)-err);
    date = CAP_SLOT_NULL;
  }
}

// Hide the messages from starting the system, unless they say that something is wrong with
// the root. Those after a shell has stopped may say why, so they stay.
static void clear_screen(uint32_t serial) {
  static const char clear[] = "\x1b[2J\x1b[H";
  static bool cleared;
  if (!cleared && !mounts_doubtful()) {
    cleared = true;
    serial_write(serial, clear, sizeof(clear) - 1);
  }
}

static int start_shell(const struct cpio_file* shell, uint32_t control,
                       uint32_t* ended) {
  struct program program;
  int err = program_load(shell->data, shell->size, SHELL_MEMORY_RESERVED,
                         MEMORY_UNLIMITED, &program);
  if (err != SYS_OK) {
    return err;
  }
  uint32_t serial;
  err = serial_connect(control, &serial);
  if (err != SYS_OK) {
    program_destroy(&program);
    return err;
  }
  clear_screen(serial);
  struct program_startup startup = {
      .argument_count = 1, .arguments = {"shell"}, .directory = "/"};
  mounts_open(&startup);
  return program_start_console(&program, serial, date, rng, &startup, ended);
}

// Keep a shell running for as long as there is a serial port.
static void use_shell(uint32_t control) {
  struct cpio_file shell;
  if (!find_program("shell", &shell)) {
    return;
  }
  do {
    uint32_t ended;
    int err = start_shell(&shell, control, &ended);
    if (err != SYS_OK) {
      log_line("initd: cannot start the shell (error -%u)", (unsigned)-err);
      return;
    }
    sys_object_wait_one(ended, SIGNAL_PEER_CLOSED, TIMEOUT_FOREVER, NULL);
    sys_cap_delete(ended);
    log_line("initd: shell has stopped");
  } while (sys_object_wait_one(control, SIGNAL_PEER_CLOSED, RESTART_DELAY_NS,
                               NULL) == SYS_ERR_TIMED_OUT);
  log_line("initd: serial port driver has stopped");
}

static void use_serial(const void* dtb) {
  struct cpio_file driver;
  if (!find_program("ns16550d", &driver)) {
    return;
  }
  uint32_t control;
  int err = serial_start(dtb, &driver, &control);
  if (err != SYS_OK) {
    log_line("initd: cannot use a serial port (error -%u)", (unsigned)-err);
    return;
  }
  use_shell(control);
}

// Get what the boot loader was told to pass on, or NULL.
static const char* boot_arguments(const void* dtb) {
  struct fdt_node node;
  if (fdt_root(dtb, &node) != 0 || fdt_first_child(dtb, &node, &node) != 0) {
    return NULL;
  }
  do {
    const char* arguments;
    size_t length;
    if (fdt_node_name_is(dtb, &node, "chosen")) {
      return fdt_property_string(dtb, &node, "bootargs", &arguments, &length) ==
                     0
                 ? arguments
                 : NULL;
    }
  } while (fdt_next_sibling(dtb, &node, &node) == 0);
  return NULL;
}

int main(void) {
  const void* dtb;
  size_t dtb_size;
  int err = memory_range_map(CAP_SLOT_DEVICE_TREE, &dtb, &dtb_size);
  if (err != SYS_OK) {
    log_line("initd: cannot map device tree (error -%u)", (unsigned)-err);
    return 1;
  }
  err = memory_range_map(CAP_SLOT_INITRAMFS, &initramfs, &initramfs_size);
  if (err != SYS_OK) {
    log_line("initd: cannot map initramfs (error -%u)", (unsigned)-err);
    return 1;
  }
  use_clock(dtb);
  use_pci(dtb);
  mounts_arrange(boot_arguments(dtb));
  use_serial(dtb);
  return 0;
}
