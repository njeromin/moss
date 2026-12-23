#pragma once

// Fake system calls for starting a program within one host process.

#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>

int sys_cap_copy(uint32_t slot, uint32_t cnode, uint32_t new_slot,
                 uint8_t rights, uint32_t* out);
int sys_cap_delete(uint32_t slot);
int sys_channel_create(uint32_t flags, uint32_t slot_a, uint32_t slot_b,
                       uint32_t* out_a, uint32_t* out_b);
int sys_channel_write(uint32_t slot, const void* data, size_t size,
                      const uint32_t* caps, size_t cap_count);
int sys_channel_read(uint32_t slot, void* data, size_t max_size, size_t* size,
                     uint32_t* caps, size_t max_caps, size_t* cap_count);
