#pragma once

#include <stdint.h>
#include <common/cpio.h>

// Start the driver for the machine's serial port, for use with <serial/client.h>.
// Fails with SYS_ERR_NOT_FOUND if there is none which is supported. Returns a
// syscall error code.
int serial_start(const void* dtb, const struct cpio_file* driver,
                 uint32_t* channel);
