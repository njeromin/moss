#pragma once

#include <stdint.h>

// Channel on which pcid reports discovered PCI functions to its caller using
// SYSCALL_CHANNEL_CALL. Each request carries up to CHANNEL_MAX_MESSAGE_CAPS
// capabilities in order:
//   caps[0]: the device's interrupt capability
//   caps[1]: read-only memory range of the device's configuration space
//   caps[2..]: memory range for each BAR i whose bit is set in bar_mask
//
// The caller matches a driver, creates its DMA context, starts it, and replies
// with SYS_OK. Only then does pcid enable bus mastering on the function.
// pcid closes the channel once it has finished scanning.
#define PCID_SLOT_DEVICES 10

struct pci_device_request {
  uint32_t id;            // Chosen by the kernel for SYSCALL_CHANNEL_CALL.
  uint32_t pci_id;        // PCI REG_ID: (device << 16) | vendor.
  uint32_t requester_id;  // (bus << 8) | (device << 3) | function.
  uint8_t bar_mask;       // Bit i set if BAR i has a capability.
  uint8_t reserved[3];
};

struct pci_device_reply {
  uint32_t id;
  int32_t status;  // SYS_OK if a driver started and confines DMA.
};

_Static_assert(sizeof(struct pci_device_request) == 16, "no padding");
_Static_assert(sizeof(struct pci_device_reply) == 8, "no padding");
