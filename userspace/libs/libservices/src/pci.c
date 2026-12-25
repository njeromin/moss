#include <services/pci.h>

#include <syscall.h>
#include <common/fdt.h>
#include <common/fdt_pci.h>
#include <pci/driver.h>
#include <program/program.h>

// pcid only enumerates the bus and slices capabilities; drivers are loaded by
// the caller (initd) using each driver's own memory settings.
#define PCID_MEMORY_RESERVED 0
#define PCID_MEMORY_LIMIT MEMORY_UNLIMITED

static uint32_t hex_digit(char c) {
  if (c >= '0' && c <= '9') {
    return (uint32_t)(c - '0');
  }
  if (c >= 'a' && c <= 'f') {
    return (uint32_t)(c - 'a' + 10);
  }
  return (uint32_t)(c - 'A' + 10);
}

static uint32_t parse_hex16(const char* p) {
  return (hex_digit(p[0]) << 12) | (hex_digit(p[1]) << 8) |
         (hex_digit(p[2]) << 4) | hex_digit(p[3]);
}

bool pci_match_id(const char* device_match, uint32_t pci_id) {
  if (device_match == NULL) {
    return false;
  }
  const char* p = device_match;
  for (;;) {
    uint32_t vendor = parse_hex16(p);
    uint32_t device = parse_hex16(p + 5);
    if (((device << 16) | vendor) == pci_id) {
      return true;
    }
    if (p[9] == '\0') {
      return false;
    }
    p += 10;
  }
}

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
                            CAP_SLOT_DEVICE_TREE};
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

bool pci_next_request(uint32_t devices, struct pci_device_request* request,
                      uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS],
                      size_t* cap_count) {
  for (;;) {
    sys_object_wait_one(devices, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                        TIMEOUT_FOREVER, NULL);
    size_t size = 0;
    *cap_count = 0;
    int err = sys_channel_read(devices, request, sizeof(*request), &size, caps,
                               CHANNEL_MAX_MESSAGE_CAPS, cap_count);
    if (err == SYS_OK && size == sizeof(*request) && *cap_count >= 2) {
      return true;
    }
    if (err == SYS_OK) {
      for (size_t i = 0; i < *cap_count; ++i) {
        sys_cap_delete(caps[i]);
      }
      continue;
    }
    if (err == SYS_ERR_WOULD_BLOCK) {
      continue;
    }
    sys_cap_delete(devices);
    return false;
  }
}

int pci_reply(uint32_t devices, uint32_t id, int32_t status) {
  struct pci_device_reply reply = {.id = id, .status = status};
  return sys_channel_write(devices, &reply, sizeof(reply), NULL, 0);
}

static void delete_caps(const uint32_t* caps, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    sys_cap_delete(caps[i]);
  }
}

int pci_start_driver(const struct pci_device_request* request,
                     const uint32_t* caps, size_t cap_count,
                     const struct cpio_file* binary, size_t memory_reserved,
                     size_t memory_limit, uint32_t* client_out) {
  size_t expected_caps = 2;
  for (uint32_t i = 0; i < 6; ++i) {
    if (request->bar_mask & (1u << i)) {
      ++expected_caps;
    }
  }
  if (cap_count != expected_caps) {
    delete_caps(caps, cap_count);
    return SYS_ERR_INVALID_ARG;
  }

  size_t reserved = memory_reserved;
  size_t limit = memory_limit != 0 ? memory_limit : MEMORY_UNLIMITED;
  if (reserved > limit) {
    reserved = limit;
  }

  struct program program;
  int err =
      program_load(binary->data, binary->size, reserved, limit, &program);
  if (err != SYS_OK) {
    delete_caps(caps, cap_count);
    return err;
  }

  uint32_t dma_slot = CAP_SLOT_NULL;
  uint32_t client = CAP_SLOT_NULL;
  uint32_t server = CAP_SLOT_NULL;
  err = sys_dma_context_create(CAP_SLOT_PCI_BRIDGE, request->requester_id, 64,
                               program.vspace, CAP_SLOT_ANY, &dma_slot);
  if (err == SYS_OK) {
    err = program_give(&program, dma_slot, PCI_DRIVER_SLOT_DMA);
  }
  // Always give/consume the remaining incoming caps.
  int irq_err = program_give(&program, caps[0], PCI_DRIVER_SLOT_IRQ);
  int cfg_err = sys_cap_copy(caps[1], program.cnode, PCI_DRIVER_SLOT_CONFIG,
                             CAP_RIGHT_READ, NULL);
  sys_cap_delete(caps[1]);
  err = err == SYS_OK ? irq_err : err;
  err = err == SYS_OK ? cfg_err : err;
  size_t next_cap = 2;
  for (uint32_t i = 0; i < 6; ++i) {
    if (!(request->bar_mask & (1u << i))) {
      continue;
    }
    int bar_err =
        program_give(&program, caps[next_cap++], PCI_DRIVER_SLOT_BAR0 + i);
    err = err == SYS_OK ? bar_err : err;
  }

  if (err == SYS_OK) {
    err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &client, &server);
    if (err == SYS_OK) {
      err = program_give(&program, server, PCI_DRIVER_SLOT_CLIENT);
    }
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
  *client_out = client;
  return SYS_OK;
}
