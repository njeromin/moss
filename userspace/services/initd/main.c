#include <log.h>
#include <syscall.h>
#include <common/cpio.h>
#include "dma_test.h"
#include "ipc_test.h"
#include "self_test.h"
#include "spawn.h"

// Free address in initd, well away from its own segments.
#define INITRAMFS_VADDR 0x20000000ULL

struct initramfs {
  const void* data;
  size_t size;
};

static int map_initramfs(struct initramfs* out) {
  size_t offset;
  int err =
      sys_memory_range_info(CAP_SLOT_INITRAMFS, MEMORY_RANGE_SIZE, &out->size);
  if (err == SYS_OK) {
    err = sys_memory_range_info(CAP_SLOT_INITRAMFS, MEMORY_RANGE_PAGE_OFFSET,
                                &offset);
  }
  if (err == SYS_OK) {
    err = sys_vspace_map(CAP_SLOT_VSPACE, CAP_SLOT_INITRAMFS, INITRAMFS_VADDR,
                         PROT_READ);
  }
  if (err == SYS_OK) {
    out->data = (const uint8_t*)INITRAMFS_VADDR + offset;
  }
  return err;
}

static int start_pcid(const struct initramfs* initramfs) {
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

  struct initramfs initramfs;
  int err = map_initramfs(&initramfs);
  if (err != SYS_OK) {
    log_line("initd: cannot map initramfs (error -%u)", (unsigned)-err);
    return 1;
  }

  // Machines without PCI have no configuration space capability.
  if (sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, NULL) ==
      SYS_OK) {
    err = start_pcid(&initramfs);
    if (err != SYS_OK) {
      log_line("initd: cannot start pcid (error -%u)", (unsigned)-err);
      return 1;
    }
  }
  return 0;
}
