#pragma once

#include <stdint.h>

// Channel on which pcid announces devices to the process which started it. Each
// message is a pci_device with one capability, the client end of a channel to the
// device's driver. pcid closes the channel once it has announced every device.
#define PCID_SLOT_DEVICES 10

enum pci_device_kind {
  PCI_DEVICE_BLOCK = 1,    // Speaks the protocol in blk/protocol.h.
  PCI_DEVICE_RNG = 2,      // Speaks the protocol in rng/protocol.h.
  PCI_DEVICE_CONSOLE = 3,  // Accepts client channels like services/serial.h.
};

struct pci_device {
  uint32_t kind;
  uint32_t requester_id;
};
