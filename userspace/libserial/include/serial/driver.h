#pragma once

#include <stdint.h>

// What a serial port driver is given when it is started.

// Client end of the port, as described in client.h.
#define SERIAL_DRIVER_SLOT_CLIENT 10
// The pages containing the registers.
#define SERIAL_DRIVER_SLOT_REGISTERS 11
#define SERIAL_DRIVER_SLOT_IRQ 12
// Channel with one message, a struct serial_setup.
#define SERIAL_DRIVER_SLOT_SETUP 13

struct serial_setup {
  uint32_t offset;          // Of the registers in their first page.
  uint32_t register_shift;  // Registers are 1 << register_shift bytes apart,
  uint32_t register_width;  // and accessed as this many bytes.
};
