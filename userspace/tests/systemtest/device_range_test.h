#pragma once

// Check access to device registers. Returns zero, or the failed step.
int device_range_test(const void* dtb);
