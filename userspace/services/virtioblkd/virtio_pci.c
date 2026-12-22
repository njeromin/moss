#include "virtio_pci.h"

#include <io.h>
#include <syscall.h>
#include <pci/driver.h>

#define CONFIG_VADDR 0x10000000ULL
// Register structures are mapped one after another from here.
#define REGISTERS_VADDR 0x20000000ULL
#define REGISTERS_SIZE 0x10000000ULL

// PCI configuration space, read 32 bits at a time.
#define PCI_STATUS 0x04
#define PCI_STATUS_CAPABILITIES (1u << 20)
#define PCI_CAPABILITIES 0x34
#define PCI_CAPABILITY_VENDOR 0x09
#define PCI_FIRST_CAPABILITY 0x40
#define PCI_CONFIG_SIZE 0x100
#define PCI_BAR_COUNT 6

// Virtio capability types
#define CAP_COMMON 1
#define CAP_NOTIFY 2
#define CAP_ISR 3
#define CAP_DEVICE 4

#define STATUS_ACKNOWLEDGE 1
#define STATUS_DRIVER 2
#define STATUS_DRIVER_OK 4
#define STATUS_FEATURES_OK 8
#define STATUS_NEEDS_RESET 0x40

#define RESET_ATTEMPTS 100000

static uint32_t pci_read(unsigned offset) {
  return *(volatile uint32_t*)(CONFIG_VADDR + offset);
}

// Map a register structure of at least min_size bytes. *next is the free address
// to use.
static int map_structure(uint32_t bar, uint32_t offset, uint32_t size,
                         size_t min_size, uintptr_t* next,
                         volatile uint8_t** out) {
  size_t bar_size;
  if (bar >= PCI_BAR_COUNT || size < min_size) {
    return SYS_ERR_INVALID_ARG;
  }
  int err = sys_memory_range_info(PCI_DRIVER_SLOT_BAR0 + bar, MEMORY_RANGE_SIZE,
                                  &bar_size);
  if (err != SYS_OK) {
    return err;
  }
  if (offset > bar_size || size > bar_size - offset) {
    return SYS_ERR_INVALID_ARG;
  }
  size_t start = offset & ~(size_t)(FRAME_SIZE - 1);
  size_t end =
      ((size_t)offset + size + FRAME_SIZE - 1) & ~(size_t)(FRAME_SIZE - 1);
  if (end - start > REGISTERS_VADDR + REGISTERS_SIZE - *next) {
    return SYS_ERR_NO_MEM;
  }
  err = sys_vspace_map(CAP_SLOT_VSPACE, PCI_DRIVER_SLOT_BAR0 + bar, *next,
                       start, end - start, PROT_READ | PROT_WRITE);
  if (err != SYS_OK) {
    return err;
  }
  *out = (volatile uint8_t*)(*next + (offset - start));
  *next += end - start;
  return SYS_OK;
}

static int map_capability(struct virtio_device* device, unsigned at,
                          uintptr_t* next) {
  uint32_t bar = pci_read(at + 4) & 0xff;
  uint32_t offset = pci_read(at + 8);
  uint32_t size = pci_read(at + 12);
  volatile uint8_t* registers;
  int err;
  // The device lists its preferred structure first, so ignore any others.
  switch (pci_read(at) >> 24) {
    case CAP_COMMON:
      if (device->common != NULL) {
        return SYS_OK;
      }
      err = map_structure(bar, offset, size, sizeof(*device->common), next,
                          &registers);
      if (err == SYS_OK) {
        device->common = (volatile struct virtio_common_config*)registers;
      }
      return err;
    case CAP_NOTIFY:
      if (device->notify != NULL) {
        return SYS_OK;
      }
      device->notify_size = size;
      device->notify_multiplier = pci_read(at + 16);
      return map_structure(bar, offset, size, sizeof(uint16_t), next,
                           &device->notify);
    case CAP_ISR:
      return device->isr != NULL
                 ? SYS_OK
                 : map_structure(bar, offset, size, 1, next, &device->isr);
    case CAP_DEVICE:
      if (device->config != NULL) {
        return SYS_OK;
      }
      device->config_size = size;
      return map_structure(bar, offset, size, 1, next, &device->config);
    default:
      return SYS_OK;
  }
}

int virtio_open(struct virtio_device* device) {
  int err = sys_vspace_map(CAP_SLOT_VSPACE, PCI_DRIVER_SLOT_CONFIG,
                           CONFIG_VADDR, 0, FRAME_SIZE, PROT_READ);
  if (err != SYS_OK) {
    return err;
  }
  *device = (struct virtio_device){0};
  uintptr_t next = REGISTERS_VADDR;
  unsigned at = (pci_read(PCI_STATUS) & PCI_STATUS_CAPABILITIES)
                    ? pci_read(PCI_CAPABILITIES) & 0xfc
                    : 0;
  // Bounded in case the list has a loop.
  for (unsigned i = 0; at >= PCI_FIRST_CAPABILITY && i < PCI_CONFIG_SIZE / 4;
       ++i) {
    uint32_t header = pci_read(at);
    if ((header & 0xff) == PCI_CAPABILITY_VENDOR) {
      err = map_capability(device, at, &next);
      if (err != SYS_OK) {
        return err;
      }
    }
    at = (header >> 8) & 0xfc;
  }
  if (device->common == NULL || device->notify == NULL || device->isr == NULL ||
      device->config == NULL) {
    return SYS_ERR_UNSUPPORTED;  // Older than virtio 1.0.
  }
  if (!virtio_reset(device)) {
    return SYS_ERR_TIMED_OUT;
  }
  device->common->device_status = STATUS_ACKNOWLEDGE;
  device->common->device_status |= STATUS_DRIVER;
  return SYS_OK;
}

int virtio_negotiate(const struct virtio_device* device, uint64_t required,
                     uint64_t optional, uint64_t* accepted) {
  volatile struct virtio_common_config* common = device->common;
  uint64_t offered = 0;
  for (uint32_t i = 0; i < 2; ++i) {
    common->device_feature_select = i;
    io_fence();
    offered |= (uint64_t)common->device_feature << (32 * i);
  }
  if ((offered & required) != required) {
    return SYS_ERR_UNSUPPORTED;
  }
  *accepted = offered & (required | optional);
  for (uint32_t i = 0; i < 2; ++i) {
    common->driver_feature_select = i;
    io_fence();
    common->driver_feature = (uint32_t)(*accepted >> (32 * i));
    io_fence();
  }
  common->device_status |= STATUS_FEATURES_OK;
  io_fence();
  return (common->device_status & STATUS_FEATURES_OK) ? SYS_OK
                                                      : SYS_ERR_UNSUPPORTED;
}

uint16_t virtio_queue_max_size(const struct virtio_device* device,
                               uint16_t queue) {
  device->common->queue_select = queue;
  io_fence();
  return device->common->queue_size;
}

static void write_address(volatile uint32_t* reg, uint64_t address) {
  reg[0] = (uint32_t)address;
  reg[1] = (uint32_t)(address >> 32);
}

int virtio_queue_enable(const struct virtio_device* device, uint16_t queue,
                        uint16_t size, uint64_t descriptors,
                        uint64_t driver_area, uint64_t device_area,
                        volatile uint16_t** notify) {
  volatile struct virtio_common_config* common = device->common;
  common->queue_select = queue;
  io_fence();
  uint64_t offset =
      (uint64_t)common->queue_notify_offset * device->notify_multiplier;
  if (offset > device->notify_size - sizeof(uint16_t) ||
      offset % sizeof(uint16_t) != 0) {
    return SYS_ERR_INVALID_ARG;
  }
  *notify = (volatile uint16_t*)(device->notify + offset);
  common->queue_size = size;
  write_address(common->queue_descriptors, descriptors);
  write_address(common->queue_driver, driver_area);
  write_address(common->queue_device, device_area);
  io_fence();
  common->queue_enable = 1;
  return SYS_OK;
}

void virtio_start(const struct virtio_device* device) {
  io_fence();
  device->common->device_status |= STATUS_DRIVER_OK;
  io_fence();
}

bool virtio_needs_reset(const struct virtio_device* device) {
  return (device->common->device_status & STATUS_NEEDS_RESET) != 0;
}

bool virtio_reset(const struct virtio_device* device) {
  device->common->device_status = 0;
  io_fence();
  for (unsigned i = 0; i < RESET_ATTEMPTS; ++i) {
    if (device->common->device_status == 0) {
      return true;
    }
    sys_yield();
  }
  return false;
}
