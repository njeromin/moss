#include <log.h>
#include <memory_range.h>
#include <syscall.h>
#include <common/cpio.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>
#include "dma_test.h"
#include "ipc_test.h"
#include "irq_test.h"
#include "memory_test.h"
#include "self_test.h"
#include "spawn.h"

// Free addresses in initd, well away from its own segments.
#define DEVICE_TREE_VADDR 0x1f000000ULL
#define INITRAMFS_VADDR 0x20000000ULL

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

static int start_pcid(const struct initramfs* initramfs, const void* dtb) {
  struct cpio_file file;
  if (cpio_find(initramfs->data, initramfs->size, "pcid", &file) != 0) {
    return SYS_ERR_NOT_FOUND;
  }
  struct program pcid;
  int err = program_load(file.data, file.size, &pcid);
  if (err == SYS_OK) {
    err = program_grant(&pcid, CAP_SLOT_PCI_CONFIG, CAP_SLOT_PCI_CONFIG);
  }
  if (err == SYS_OK) {
    err = program_grant(&pcid, CAP_SLOT_PCI_MEMORY, CAP_SLOT_PCI_MEMORY);
  }
  if (err == SYS_OK) {
    err = program_grant(&pcid, CAP_SLOT_PCI_BRIDGE, CAP_SLOT_PCI_BRIDGE);
  }
  if (err == SYS_OK) {
    err = program_grant(&pcid, CAP_SLOT_DEVICE_TREE, CAP_SLOT_DEVICE_TREE);
  }
  if (err == SYS_OK) {
    err = grant_pci_lines(&pcid, dtb);
  }
  if (err == SYS_OK) {
    err = program_start(&pcid);
  }
  return err;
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
  failed_step = dma_test();
  if (failed_step != 0) {
    log_line("initd: DMA test failed at step %u", (unsigned)failed_step);
    return failed_step;
  }

  const void* dtb;
  size_t dtb_size;
  int err = memory_range_map(CAP_SLOT_DEVICE_TREE, DEVICE_TREE_VADDR, &dtb,
                             &dtb_size);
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
  err = memory_range_map(CAP_SLOT_INITRAMFS, INITRAMFS_VADDR, &initramfs.data,
                         &initramfs.size);
  if (err != SYS_OK) {
    log_line("initd: cannot map initramfs (error -%u)", (unsigned)-err);
    return 1;
  }

  // Machines without PCI have no configuration space capability.
  if (sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, NULL) ==
      SYS_OK) {
    err = start_pcid(&initramfs, dtb);
    if (err != SYS_OK) {
      log_line("initd: cannot start pcid (error -%u)", (unsigned)-err);
      return 1;
    }
  }
  return 0;
}
