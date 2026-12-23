#pragma once

// Register accesses go to a model of the device.

#include <stdint.h>

static inline void io_fence(void) {}

uint8_t io_read8(const volatile void* address);
uint32_t io_read32(const volatile void* address);
void io_write8(volatile void* address, uint8_t value);
void io_write32(volatile void* address, uint32_t value);
