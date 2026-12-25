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
#include <rng/client.h>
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
#define MAX_CONSOLES 8

struct console {
  uint32_t control;
  uint32_t ended;
  uint64_t restart_at;
  bool alive;
  bool running;
  bool cleared;
};

static struct console consoles[MAX_CONSOLES];
static size_t console_count;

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

static void add_console(uint32_t control) {
  if (console_count >= MAX_CONSOLES) {
    log_line("initd: too many consoles");
    sys_cap_delete(control);
    return;
  }
  consoles[console_count++] = (struct console){
      .control = control,
      .ended = CAP_SLOT_NULL,
      .alive = true,
  };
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
    } else if (device.kind == PCI_DEVICE_CONSOLE) {
      log_line("initd: found console device (%04x)", device.requester_id);
      add_console(channel);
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
static void clear_screen(struct console* console, uint32_t serial) {
  static const char clear[] = "\x1b[2J\x1b[H";
  if (!console->cleared && !mounts_doubtful()) {
    console->cleared = true;
    serial_write(serial, clear, sizeof(clear) - 1);
  }
}

static int start_shell(const struct cpio_file* shell, struct console* console,
                       uint32_t* ended) {
  struct program program;
  int err = program_load(shell->data, shell->size, SHELL_MEMORY_RESERVED,
                         MEMORY_UNLIMITED, &program);
  if (err != SYS_OK) {
    return err;
  }
  uint32_t child_rng = CAP_SLOT_NULL;
  if (rng != CAP_SLOT_NULL && rng_clone(rng, &child_rng) != 0) {
    log_line("initd: cannot clone rng channel");
    child_rng = CAP_SLOT_NULL;
  }
  uint32_t serial;
  err = serial_connect(console->control, &serial);
  if (err != SYS_OK) {
    if (child_rng != CAP_SLOT_NULL) {
      sys_cap_delete(child_rng);
    }
    program_destroy(&program);
    return err;
  }
  clear_screen(console, serial);
  struct program_startup startup = {
      .argument_count = 1, .arguments = {"shell"}, .directory = "/"};
  mounts_open(&startup);
  return program_start_console(&program, serial, date, child_rng, &startup,
                               ended);
}

static uint64_t control_bit(size_t index) {
  return 1ULL << (index * 2);
}

static uint64_t ended_bit(size_t index) {
  return 1ULL << (index * 2 + 1);
}

static void launch_console_shell(const struct cpio_file* shell, uint32_t wake,
                                 size_t index) {
  struct console* console = &consoles[index];
  int err = start_shell(shell, console, &console->ended);
  if (err != SYS_OK) {
    log_line("initd: cannot start the shell (error -%u)", (unsigned)-err);
    console->alive = false;
    sys_cap_delete(console->control);
    return;
  }
  console->running = true;
  console->restart_at = 0;
  err = sys_channel_bind(console->ended, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                         wake, ended_bit(index));
  if (err != SYS_OK) {
    log_line("initd: cannot watch shell (error -%u)", (unsigned)-err);
    console->alive = false;
    console->running = false;
    sys_cap_delete(console->ended);
    console->ended = CAP_SLOT_NULL;
    sys_cap_delete(console->control);
  }
}

static void request_reset(uint32_t type) {
  log_line("initd: %s",
           type == SYSTEM_RESET_SHUTDOWN ? "powering off" : "rebooting");
  mounts_sync();
  int err = sys_system_reset(CAP_SLOT_POWER, type);
  log_line("initd: system reset failed (error -%u)", (unsigned)-err);
}

static void check_shell_ended(size_t index, uint64_t now) {
  struct console* console = &consoles[index];
  if (!console->running) {
    return;
  }
  uint32_t request = 0;
  size_t size = 0;
  size_t cap_count = 0;
  int err = sys_channel_read(console->ended, &request, sizeof(request), &size,
                             NULL, 0, &cap_count);
  if (err == SYS_OK && size == sizeof(request) &&
      (request == SYSTEM_RESET_SHUTDOWN || request == SYSTEM_RESET_REBOOT ||
       request == SYSTEM_RESET_WARM_REBOOT)) {
    request_reset(request);
    return;
  }
  if (err != SYS_OK && err != SYS_ERR_WOULD_BLOCK) {
    sys_cap_delete(console->ended);
    console->ended = CAP_SLOT_NULL;
    console->running = false;
    log_line("initd: shell has stopped");
    if (console->alive) {
      console->restart_at = now + RESTART_DELAY_NS;
    }
  }
}
static void run_consoles(void) {
  if (console_count == 0) {
    return;
  }
  struct cpio_file shell;
  if (!find_program("shell", &shell)) {
    return;
  }
  uint32_t wake;
  if (sys_notification_create(CAP_SLOT_ANY, &wake) != SYS_OK) {
    log_line("initd: cannot create console notification");
    return;
  }
  for (size_t i = 0; i < console_count; ++i) {
    if (sys_channel_bind(consoles[i].control, SIGNAL_PEER_CLOSED, wake,
                         control_bit(i)) != SYS_OK) {
      consoles[i].alive = false;
      sys_cap_delete(consoles[i].control);
      continue;
    }
    launch_console_shell(&shell, wake, i);
  }

  for (;;) {
    bool any_active = false;
    uint64_t now = 0;
    sys_clock_get(&now);
    uint64_t timeout = TIMEOUT_FOREVER;
    for (size_t i = 0; i < console_count; ++i) {
      struct console* console = &consoles[i];
      if (!console->alive) {
        continue;
      }
      if (!console->running && console->restart_at != 0) {
        if (now >= console->restart_at) {
          launch_console_shell(&shell, wake, i);
          if (!console->alive) {
            continue;
          }
        } else {
          uint64_t wait = console->restart_at - now;
          if (wait < timeout) {
            timeout = wait;
          }
        }
      }
      any_active = true;
    }
    if (!any_active) {
      break;
    }
    uint64_t bits = 0;
    int err = sys_notification_wait(wake, timeout, &bits);
    if (err != SYS_OK && err != SYS_ERR_TIMED_OUT) {
      break;
    }
    sys_clock_get(&now);
    for (size_t i = 0; i < console_count; ++i) {
      struct console* console = &consoles[i];
      if (bits & control_bit(i)) {
        if (console->alive) {
          log_line("initd: console driver has stopped");
          console->alive = false;
          console->restart_at = 0;
          sys_cap_delete(console->control);
        }
      }
      if ((bits & ended_bit(i)) && console->running) {
        check_shell_ended(i, now);
      }
    }
  }
  sys_cap_delete(wake);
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
  add_console(control);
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
  run_consoles();
  return 0;
}
