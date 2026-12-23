#pragma once

#include <stdint.h>

// What a serial port driver is given when it is started.

// Channel whose first message is a struct serial_setup. Each later one is empty and
// brings a client's channel, used as described in client.h. The clients are served in
// turn, each until its channel closes.
#define SERIAL_DRIVER_SLOT_CONTROL 10
// The pages containing the registers.
#define SERIAL_DRIVER_SLOT_REGISTERS 11
#define SERIAL_DRIVER_SLOT_IRQ 12

struct serial_setup {
  uint32_t offset;          // Of the registers in their first page.
  uint32_t register_shift;  // Registers are 1 << register_shift bytes apart,
  uint32_t register_width;  // and accessed as this many bytes.
};
