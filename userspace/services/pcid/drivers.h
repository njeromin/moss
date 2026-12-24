#pragma once

#include <stdint.h>
#include "bars.h"
#include "config.h"

struct driver;

// Map the initramfs, which drivers are loaded from. Returns a syscall error code.
int drivers_init(void);

// Find the driver for a device by its REG_ID value, or NULL.
const struct driver* driver_find(uint32_t id);

// Start a driver with access to one device only, and announce the device. Logs
// the reason if it fails, and leaves the device unable to use DMA.
void driver_start(const struct driver* driver, struct pci_function at,
                  const struct bar_windows* windows, const struct bars* bars,
                  uint32_t interrupt_line);
