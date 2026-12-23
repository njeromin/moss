#pragma once

// Fake system calls for running malloc in a host process.

#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>

void sys_yield(void);
int sys_cap_delete(uint32_t slot);
int sys_frame_alloc(size_t count, uint32_t slot, uint32_t* out);
