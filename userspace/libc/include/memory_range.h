#pragma once

#include <stddef.h>
#include <stdint.h>

// Map a read-only memory range capability, and find where its contents start. Returns a syscall error code.
int memory_range_map(uint32_t slot, const void** data, size_t* size);
