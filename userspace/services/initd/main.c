#include <log.h>
#include <memory_range.h>
#include <stdbool.h>
#include <syscall.h>
#include <common/cpio.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>
#include <blk/client.h>
#include <pci/devices.h>
#include <program/program.h>
#include "affinity_test.h"
#include "blk_test.h"
#include "dma_test.h"
#include "filesystem.h"
#include "ipc_test.h"
#include "irq_test.h"
#include "limits_test.h"
#include "malloc_test.h"
#include "memory_test.h"
#include "process_test.h"
#include "program_test.h"
#include "self_test.h"

// Enough for one driver. Others count towards it as well.
#define PCID_MEMORY_RESERVED (1024 * 1024)
#define PCID_MEMORY_LIMIT (64 * 1024 * 1024)

struct initramfs {
  const void* data;
  size_t size;
};

// Give pcid the lines which PCI devices can use, and no others.
static int grant_pci_lines(const struct program* pcid, const void* dtb) {
  struct fdt_node bridge;
  uint32_t first;
  uint32_t count;
  uint32_t lines;
  if (fdt_find_compatible(dtb, "pci-host-ecam-generic", &bridge) != 0 ||
      fdt_pci_interrupt_range(dtb, &bridge, &first, &count) != 0) {
    return SYS_OK;
  }
  int err = sys_irq_range_slice(CAP_SLOT_IRQ_LINES, first, count, CAP_SLOT_ANY,
                                &lines);
  if (err == SYS_ERR_INVALID_CAP) {
    return SYS_OK;  // The kernel has no controller.
  }
  if (err == SYS_OK) {
    err = program_grant(pcid, lines, CAP_SLOT_IRQ_LINES);
    sys_cap_delete(lines);
  }
  return err;
}

static int grant_pcid(const struct program* pcid, const void* dtb,
                      uint32_t devices) {
  const uint32_t slots[] = {CAP_SLOT_PCI_CONFIG, CAP_SLOT_PCI_MEMORY,
                            CAP_SLOT_PCI_BRIDGE, CAP_SLOT_DEVICE_TREE,
                            CAP_SLOT_INITRAMFS};
  for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); ++i) {
    int err = program_grant(pcid, slots[i], slots[i]);
    if (err != SYS_OK) {
      return err;
    }
  }
  int err = program_grant(pcid, devices, PCID_SLOT_DEVICES);
  return err == SYS_OK ? grant_pci_lines(pcid, dtb) : err;
}

static int start_pcid(const struct cpio_file* file, const void* dtb,
                      uint32_t devices) {
  struct program pcid;
  int err = program_load(file->data, file->size, PCID_MEMORY_RESERVED,
                         PCID_MEMORY_LIMIT, &pcid);
  if (err != SYS_OK) {
    return err;
  }
  err = grant_pcid(&pcid, dtb, devices);
  if (err != SYS_OK) {
    program_destroy(&pcid);
    return err;
  }
  return program_start(&pcid);
}

static void use_disk(uint32_t channel, const struct cpio_file* ext2d) {
  struct blk_info info;
  int status = blk_get_info(channel, &info);
  if (status != BLK_OK) {
    log_line("initd: disk is not available (error -%u)", (unsigned)-status);
    sys_cap_delete(channel);
    return;
  }
  log_line("initd: disk has %u sectors", (unsigned)info.sectors);
  bool is_test_disk;
  int failed_step = blk_test(channel, &info, &is_test_disk);
  if (failed_step != 0) {
    log_line("initd: disk test failed at step %u", (unsigned)failed_step);
  } else if (is_test_disk) {
    log_line("initd: %s disk test passed with %u-byte blocks",
             info.read_only ? "read-only" : "writable", info.block_size);
  }
  if (failed_step != 0 || is_test_disk) {
    sys_cap_delete(channel);
    return;
  }
  // Any disk may have a filesystem, which ext2d finds out.
  filesystem_use(channel, ext2d);
}

// Take over the devices which pcid finds, until it has finished.
static void use_devices(uint32_t devices, const struct cpio_file* ext2d) {
  for (;;) {
    sys_object_wait_one(devices, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                        TIMEOUT_FOREVER, NULL);
    struct pci_device device;
    uint32_t channel;
    size_t size;
    size_t cap_count;
    if (sys_channel_read(devices, &device, sizeof(device), &size, &channel, 1,
                         &cap_count) != SYS_OK ||
        size != sizeof(device) || cap_count != 1) {
      break;
    }
    if (device.kind == PCI_DEVICE_BLOCK) {
      use_disk(channel, ext2d);
    } else {
      sys_cap_delete(channel);
    }
  }
  sys_cap_delete(devices);
}

int main(void) {
  int failed_step = self_test();
  if (failed_step != 0) {
    log_line("initd: self test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  log_line("initd: self test passed");
  failed_step = memory_test();
  if (failed_step != 0) {
    log_line("initd: memory test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  log_line("initd: memory test passed");
  failed_step = ipc_test();
  if (failed_step != 0) {
    log_line("initd: IPC test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  failed_step = affinity_test();
  if (failed_step != 0) {
    log_line("initd: affinity test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  log_line("initd: affinity test passed");
  failed_step = malloc_test();
  if (failed_step != 0) {
    log_line("initd: malloc test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  log_line("initd: malloc test passed");
  failed_step = dma_test();
  if (failed_step != 0) {
    log_line("initd: DMA test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }

  const void* dtb;
  size_t dtb_size;
  int err = memory_range_map(CAP_SLOT_DEVICE_TREE, &dtb, &dtb_size);
  if (err != SYS_OK) {
    log_line("initd: cannot map device tree (error -%u)", (unsigned)-err);
    return 1;
  }
  failed_step = irq_test(dtb);
  if (failed_step != 0) {
    log_line("initd: interrupt test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }

  struct initramfs initramfs;
  err = memory_range_map(CAP_SLOT_INITRAMFS, &initramfs.data, &initramfs.size);
  if (err != SYS_OK) {
    log_line("initd: cannot map initramfs (error -%u)", (unsigned)-err);
    return 1;
  }

  struct cpio_file pcid;
  if (cpio_find(initramfs.data, initramfs.size, "pcid", &pcid) != 0) {
    log_line("initd: cannot find pcid");
    return 1;
  }
  struct cpio_file ext2d;
  if (cpio_find(initramfs.data, initramfs.size, "ext2d", &ext2d) != 0) {
    log_line("initd: cannot find ext2d");
    return 1;
  }
  failed_step = program_test(pcid.data, pcid.size);
  if (failed_step != 0) {
    log_line("initd: program test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  log_line("initd: program test passed");
  struct cpio_file testchild;
  if (cpio_find(initramfs.data, initramfs.size, "testchild", &testchild) != 0) {
    log_line("initd: cannot find testchild");
    return 1;
  }
  failed_step = limits_test(testchild.data, testchild.size);
  if (failed_step != 0) {
    log_line("initd: limits test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  log_line("initd: limits test passed");
  failed_step = process_test(testchild.data, testchild.size);
  if (failed_step != 0) {
    log_line("initd: process test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }
  log_line("initd: process test passed");

  // Machines without PCI have no configuration space capability.
  if (sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, NULL) ==
      SYS_OK) {
    uint32_t devices;
    uint32_t pcid_end;
    err =
        sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &devices, &pcid_end);
    if (err == SYS_OK) {
      err = start_pcid(&pcid, dtb, pcid_end);
      // Only pcid keeps it, to show when it has finished.
      sys_cap_delete(pcid_end);
    }
    if (err != SYS_OK) {
      log_line("initd: cannot start pcid (error -%u)", (unsigned)-err);
      return 1;
    }
    use_devices(devices, &ext2d);
  }
  return 0;
}
