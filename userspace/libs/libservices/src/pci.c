#include <services/pci.h>

#include <syscall.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>
#include <program/program.h>

// Enough for one driver. Others count towards it as well.
#define PCID_MEMORY_RESERVED (1024 * 1024)
#define PCID_MEMORY_LIMIT (64 * 1024 * 1024)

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
    err = program_give(pcid, lines, CAP_SLOT_IRQ_LINES);
  }
  return err;
}

static int grant_pcid(const struct program* pcid, const void* dtb) {
  const uint32_t slots[] = {CAP_SLOT_PCI_CONFIG, CAP_SLOT_PCI_MEMORY,
                            CAP_SLOT_PCI_BRIDGE, CAP_SLOT_DEVICE_TREE,
                            CAP_SLOT_INITRAMFS};
  for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); ++i) {
    int err = program_grant(pcid, slots[i], slots[i]);
    if (err != SYS_OK) {
      return err;
    }
  }
  int err = program_grant(pcid, CAP_SLOT_PCI_MEMORY64, CAP_SLOT_PCI_MEMORY64);
  if (err != SYS_OK && err != SYS_ERR_INVALID_CAP) {
    return err;
  }
  return grant_pci_lines(pcid, dtb);
}

// Takes over the channel for reporting devices, even if it fails.
static int start(const struct cpio_file* file, const void* dtb,
                 uint32_t devices) {
  struct program pcid;
  int err = program_load(file->data, file->size, PCID_MEMORY_RESERVED,
                         PCID_MEMORY_LIMIT, &pcid);
  if (err != SYS_OK) {
    sys_cap_delete(devices);
    return err;
  }
  // Only pcid has it, so its closing shows when pcid has finished.
  err = program_give(&pcid, devices, PCID_SLOT_DEVICES);
  if (err == SYS_OK) {
    err = grant_pcid(&pcid, dtb);
  }
  if (err != SYS_OK) {
    program_destroy(&pcid);
    return err;
  }
  return program_start(&pcid);
}

int pci_start(const void* dtb, const struct cpio_file* pcid,
              uint32_t* devices) {
  // Machines without PCI have no configuration space capability.
  if (sys_memory_range_info(CAP_SLOT_PCI_CONFIG, MEMORY_RANGE_SIZE, NULL) !=
      SYS_OK) {
    return SYS_ERR_NOT_FOUND;
  }
  uint32_t pcid_end;
  int err =
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, devices, &pcid_end);
  if (err == SYS_OK) {
    err = start(pcid, dtb, pcid_end);
    if (err != SYS_OK) {
      sys_cap_delete(*devices);
    }
  }
  return err;
}

bool pci_next_device(uint32_t devices, struct pci_device* device,
                     uint32_t* channel) {
  sys_object_wait_one(devices, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                      TIMEOUT_FOREVER, NULL);
  size_t size;
  size_t cap_count;
  if (sys_channel_read(devices, device, sizeof(*device), &size, channel, 1,
                       &cap_count) == SYS_OK &&
      size == sizeof(*device) && cap_count == 1) {
    return true;
  }
  sys_cap_delete(devices);
  return false;
}
