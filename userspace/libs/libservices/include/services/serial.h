#pragma once

#include <stdint.h>
#include <common/cpio.h>
#include <common/fdt_device.h>

// These return a syscall error code.

// Start the serial driver for a device found in the device tree. The control
// channel closes if the driver stops, and the driver stops once it is closed
// and the last client has gone.
int serial_start_device(const struct fdt_device* device,
                        const struct cpio_file* driver, uint32_t* control);

// Start the driver for the machine's serial port. Fails with SYS_ERR_NOT_FOUND if
// there is none which is supported.
int serial_start(const void* dtb, const struct cpio_file* driver,
                 uint32_t* control);

// Get a channel to the port, for use with <serial/client.h>. Only one is served at a
// time. Others wait until those before them have been closed.
int serial_connect(uint32_t control, uint32_t* channel);
