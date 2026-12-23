#pragma once

#include <stdbool.h>
#include <stdint.h>

// Test a filesystem made by tests/ext2/test_image.py, and log what is in it for
// the script to check. Others are left alone. Returns the step that failed, or
// zero.
int fs_test(uint32_t root, bool* is_test);
