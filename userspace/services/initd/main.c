#include <log.h>
#include <memory_range.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <common/cpio.h>
#include <blk/client.h>
#include <fsd/client.h>
#include <program/console.h>
#include <program/program.h>
#include <serial/client.h>
#include <services/clock.h>
#include <services/filesystem.h>
#include <services/pci.h>
#include <services/serial.h>

// Enough to say what is wrong when other programs use up the memory.
#define SHELL_MEMORY_RESERVED (4 * 1024 * 1024)
#define RESTART_DELAY_NS 1000000000ULL

static const void* initramfs;
static size_t initramfs_size;

// Root directories of the filesystems, and where programs see them. The first one is the
// root.
static const char* const mount_paths[] = {
    "/",          "/mnt/disk1", "/mnt/disk2", "/mnt/disk3",
    "/mnt/disk4", "/mnt/disk5", "/mnt/disk6", "/mnt/disk7"};
#define MAX_FILESYSTEMS (sizeof(mount_paths) / sizeof(mount_paths[0]))
_Static_assert(MAX_FILESYSTEMS <= PROGRAM_MAX_ENTRIES, "programs get all");
static uint32_t filesystems[MAX_FILESYSTEMS];
static size_t filesystem_count;

// Page which tells the date, if there is a clock.
static uint32_t date = CAP_SLOT_NULL;

static bool find_program(const char* name, struct cpio_file* file) {
  if (cpio_find(initramfs, initramfs_size, name, file) != 0) {
    log_line("initd: cannot find %s", name);
    return false;
  }
  return true;
}

// Any disk may have a filesystem, which ext2d finds out.
static void use_disk(uint32_t disk) {
  struct blk_info info;
  int status = blk_get_info(disk, &info);
  if (status != BLK_OK) {
    log_line("initd: disk is not available (error -%u)", (unsigned)-status);
    sys_cap_delete(disk);
    return;
  }
  log_line("initd: disk has %u sectors", (unsigned)info.sectors);
  struct cpio_file ext2d;
  if (!find_program("ext2d", &ext2d)) {
    sys_cap_delete(disk);
    return;
  }
  uint32_t channel;
  int err = filesystem_start(disk, date, &ext2d, &channel);
  if (err != SYS_OK) {
    log_line("initd: cannot start ext2d (error -%u)", (unsigned)-err);
    return;
  }
  // This also waits until ext2d is ready, or has given up.
  struct fsd_attr attr;
  if (fsd_client_stat(channel, &attr) != FSD_SUCCESS) {
    fsd_client_close(channel);  // ext2d has said why.
  } else if (filesystem_count == MAX_FILESYSTEMS) {
    log_line("initd: not using this filesystem, as there are too many");
    fsd_client_close(channel);
  } else {
    log_line("initd: this filesystem is %s", mount_paths[filesystem_count]);
    filesystems[filesystem_count++] = channel;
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

// Hide the messages from starting the system. Those after a shell has stopped may say
// why, so they stay.
static void clear_screen(uint32_t serial) {
  static const char clear[] = "\x1b[2J\x1b[H";
  static bool cleared;
  if (!cleared) {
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
  for (size_t i = 0; i < filesystem_count; ++i) {
    struct namespace_entry* entry = &startup.entries[startup.entry_count];
    if (fsd_client_open(filesystems[i], "/",
                        FSD_OPEN_DIRECTORY | FSD_OPEN_NEW_CLIENT,
                        &entry->channel, NULL) == FSD_SUCCESS) {
      entry->path = mount_paths[i];
      ++startup.entry_count;
    } else {
      log_line("initd: cannot open %s", mount_paths[i]);
    }
  }
  return program_start_console(&program, serial, date, &startup, ended);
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
  use_serial(dtb);
  return 0;
}
