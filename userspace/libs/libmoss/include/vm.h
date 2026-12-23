#pragma once

#include <stddef.h>
#include <stdint.h>

// Mapping memory in this process. Functions return a syscall error code.

// Map part of a frame or memory range, given as for sys_vspace_map, at a free
// address which the kernel picks.
int vm_map(uint32_t slot, size_t offset, size_t size, uint32_t access,
           void** address);
// Unmap whole mappings. The size is in whole pages.
int vm_unmap(const volatile void* address, size_t size);
