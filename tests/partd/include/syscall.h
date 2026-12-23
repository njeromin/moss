#pragma once

// Fake system calls for running partd within a host process.

#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>

int sys_cap_delete(uint32_t slot);
int sys_frame_alloc(size_t pages, uint32_t slot, uint32_t* out);
int sys_channel_create(uint32_t flags, uint32_t slot_a, uint32_t slot_b,
                       uint32_t* out_a, uint32_t* out_b);
int sys_channel_write(uint32_t slot, const void* data, size_t size,
                      const uint32_t* caps, size_t cap_count);
int sys_channel_read(uint32_t slot, void* data, size_t max_size, size_t* size,
                     uint32_t* caps, size_t max_caps, size_t* cap_count);
int sys_channel_bind(uint32_t slot, uint32_t signals, uint32_t notification,
                     uint64_t bits);
int sys_notification_create(uint32_t slot, uint32_t* out);
int sys_notification_wait(uint32_t slot, uint64_t timeout, uint64_t* bits);
