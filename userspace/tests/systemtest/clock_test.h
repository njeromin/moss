#pragma once

#include <common/cpio.h>
#include <common/fdt_device.h>

// Test the driver of a real-time clock. Returns the step that failed, or zero.
int clock_test(const struct fdt_device* device, const struct cpio_file* driver);
