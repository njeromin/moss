#include <log.h>
#include <memory_range.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <common/cpio.h>
#include <blk/client.h>
#include <fsd/client.h>
#include <serial/client.h>
#include <services/clock.h>
#include <services/filesystem.h>
#include <services/pci.h>
#include <services/serial.h>
#include "affinity_test.h"
#include "blk_test.h"
#include "clock_test.h"
#include "device_range_test.h"
#include "dma_test.h"
#include "fp_test.h"
#include "fs_test.h"
#include "futex_test.h"
#include "ipc_test.h"
#include "irq_test.h"
#include "limits_test.h"
#include "malloc_test.h"
#include "memory_test.h"
#include "process_test.h"
#include "program_test.h"
#include "self_test.h"

// Tests of the running system. This takes the place of initd in its own initramfs, so
// it starts with everything that the kernel gives to initd.

static const void* initramfs;
static size_t initramfs_size;

// Log the result of a test, which is the step that failed or zero.
static bool passed(const char* name, int failed_step) {
  if (failed_step != 0) {
    log_line("systemtest: %s test failed at step %u", name,
             (unsigned)failed_step);
    return false;
  }
  log_line("systemtest: %s test passed", name);
  return true;
}

static bool find_program(const char* name, struct cpio_file* file) {
  if (cpio_find(initramfs, initramfs_size, name, file) != 0) {
    log_line("systemtest: cannot find %s", name);
    return false;
  }
  return true;
}

static void test_filesystem(uint32_t disk) {
  struct cpio_file ext2d;
  uint32_t root;
  if (!find_program("ext2d", &ext2d)) {
    sys_cap_delete(disk);
    return;
  }
  int err = filesystem_start(disk, CAP_SLOT_NULL, &ext2d, &root);
  if (err != SYS_OK) {
    log_line("systemtest: cannot start ext2d (error -%u)", (unsigned)-err);
    return;
  }
  // This also waits until ext2d is ready, or has given up.
  struct fsd_attr attr;
  bool is_test = false;
  if (fsd_client_stat(root, &attr) == FSD_SUCCESS) {
    int failed_step = fs_test(root, &is_test);
    if (failed_step != 0 || is_test) {
      passed("filesystem", failed_step);
    }
  }
  fsd_client_close(root);
}

static void test_disk(uint32_t disk) {
  struct blk_info info;
  int status = blk_get_info(disk, &info);
  if (status != BLK_OK) {
    log_line("systemtest: disk is not available (error -%u)",
             (unsigned)-status);
    sys_cap_delete(disk);
    return;
  }
  log_line("systemtest: disk has %u sectors", (unsigned)info.sectors);
  bool is_test_disk;
  int failed_step = blk_test(disk, &info, &is_test_disk);
  if (failed_step != 0) {
    log_line("systemtest: disk test failed at step %u", (unsigned)failed_step);
  } else if (is_test_disk) {
    log_line("systemtest: %s disk test passed with %u-byte blocks",
             info.read_only ? "read-only" : "writable", info.block_size);
  } else {
    test_filesystem(disk);
    return;
  }
  sys_cap_delete(disk);
}

static bool test_clock(const void* dtb) {
  struct fdt_device device;
  struct cpio_file driver;
  const char* name = clock_find(dtb, &device);
  if (name == NULL) {
    log_line("systemtest: there is no clock");
    return true;
  }
  return find_program(name, &driver) &&
         passed("clock", clock_test(&device, &driver));
}

static bool test_devices(const void* dtb, const struct cpio_file* pcid) {
  uint32_t devices;
  int err = pci_start(dtb, pcid, &devices);
  if (err != SYS_OK) {
    log_line("systemtest: cannot start pcid (error -%u)", (unsigned)-err);
    return err == SYS_ERR_NOT_FOUND;
  }
  struct pci_device_request request;
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t cap_count;
  while (pci_next_request(devices, &request, caps, &cap_count)) {
    struct cpio_file driver;
    if ((request.pci_id == 0x10421af4 || request.pci_id == 0x10011af4) &&
        find_program("virtioblkd", &driver)) {
      uint32_t channel = CAP_SLOT_NULL;
      err = pci_start_driver(&request, caps, cap_count, &driver, 0, 0,
                             &channel);
      pci_reply(devices, request.id, err);
      if (err == SYS_OK) {
        test_disk(channel);
      }
    } else {
      for (size_t i = 0; i < cap_count; ++i) {
        sys_cap_delete(caps[i]);
      }
      pci_reply(devices, request.id, SYS_ERR_NOT_FOUND);
    }
  }
  return true;
}

// Send back all input, until the driver stops.
static void echo(uint32_t channel) {
  char data[SERIAL_MAX_INPUT];
  size_t size;
  while (serial_read(channel, data, TIMEOUT_FOREVER, &size) == SYS_OK) {
    size_t start = 0;
    for (size_t i = 0; i < size; ++i) {
      if (data[i] == '\r') {
        // The enter key only sends this.
        serial_write(channel, data + start, i + 1 - start);
        serial_write(channel, "\n", 1);
        start = i + 1;
      }
    }
    if (serial_write(channel, data + start, size - start) != SYS_OK) {
      return;
    }
  }
}

static void use_serial(const void* dtb) {
  struct cpio_file driver;
  uint32_t control;
  uint32_t serial;
  if (!find_program("ns16550d", &driver)) {
    return;
  }
  int err = serial_start(dtb, &driver, &control);
  if (err == SYS_OK) {
    err = serial_connect(control, &serial);
  }
  if (err != SYS_OK) {
    log_line("systemtest: cannot use a serial port (error -%u)",
             (unsigned)-err);
    return;
  }
  log_line("systemtest: serial port is ready, and sends back what you type");
  echo(serial);
}

int main(void) {
  const void* dtb;
  size_t dtb_size;
  struct cpio_file pcid;
  struct cpio_file testchild;
  if (!passed("self", self_test()) || !passed("memory", memory_test()) ||
      !passed("IPC", ipc_test()) || !passed("affinity", affinity_test()) ||
      !passed("floating-point", fp_test()) || !passed("futex", futex_test()) ||
      !passed("malloc", malloc_test()) || !passed("DMA", dma_test())) {
    return 1;
  }
  if (memory_range_map(CAP_SLOT_DEVICE_TREE, &dtb, &dtb_size) != SYS_OK ||
      memory_range_map(CAP_SLOT_INITRAMFS, &initramfs, &initramfs_size) !=
          SYS_OK) {
    log_line("systemtest: cannot map the device tree and initramfs");
    return 1;
  }
  if (!passed("device range", device_range_test(dtb)) ||
      !passed("interrupt", irq_test(dtb)) || !find_program("pcid", &pcid) ||
      !find_program("testchild", &testchild) ||
      !passed("program", program_test(pcid.data, pcid.size)) ||
      !passed("limits", limits_test(testchild.data, testchild.size)) ||
      !passed("process", process_test(testchild.data, testchild.size)) ||
      !test_clock(dtb) || !test_devices(dtb, &pcid)) {
    return 1;
  }
  log_line("systemtest: finished");
  use_serial(dtb);
  return 0;
}
