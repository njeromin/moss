#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <blk/client.h>

// Exercise a disk made by tests/system/boot/test_disk.py. Any other disk is left alone,
// as this overwrites part of it. Returns zero or the failing step.
int blk_test(uint32_t channel, const struct blk_info* info, bool* is_test_disk);
