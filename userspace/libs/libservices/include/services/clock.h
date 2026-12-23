#pragma once

#include <stdint.h>
#include <common/cpio.h>
#include <common/fdt_device.h>

// What a driver for a real-time clock is given when it is started. It writes the date
// to the page, described in <program/clock.h>, and ends.

// The page containing the registers, which start at its beginning.
#define CLOCK_DRIVER_SLOT_REGISTERS 10
#define CLOCK_DRIVER_SLOT_PAGE 11

// Find a real-time clock and the name of the driver for it. Returns NULL if there is
// none which is supported.
const char* clock_find(const void* dtb, struct fdt_device* device);

// Start the driver and get the page for the date, to be given to programs. Returns a
// syscall error code.
int clock_start(const struct fdt_device* device, const struct cpio_file* driver,
                uint32_t* page);
