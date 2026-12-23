#pragma once

#include <stddef.h>
#include <stdint.h>

// Use a serial port through its driver's channel. Bytes are passed on unchanged in
// both directions, in messages of any size. These return a syscall error code.

// The most bytes in a message from the driver.
#define SERIAL_MAX_INPUT 256

// Wait for input. The buffer must have room for SERIAL_MAX_INPUT bytes. Fails with
// SYS_ERR_TIMED_OUT if there is none in time.
int serial_read(uint32_t channel, void* data, uint64_t timeout_ns,
                size_t* size);

// Send everything to the driver, waiting whenever it is behind. The last bytes may
// not have reached the port yet when this returns.
int serial_write(uint32_t channel, const void* data, size_t size);
