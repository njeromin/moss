#pragma once

#include <stdint.h>
#include "bars.h"
#include "config.h"

// Report a discovered PCI function and its sliced capabilities (IRQ, read-only
// config space, and BARs) to initd. Enables bus mastering only if initd starts
// a driver with a DMA context and replies SYS_OK.
void device_announce(struct pci_function at, uint32_t pci_id,
                     const struct bar_windows* windows, const struct bars* bars,
                     uint32_t interrupt_line);
