#pragma once

#include <stdint.h>

// Order every earlier access before every later one, for both memory and device
// registers. Compiler and thread fences only order memory.
static inline void io_fence(void) {
#if defined(__riscv)
  __asm__ volatile("fence iorw, iorw" : : : "memory");
#else
  __sync_synchronize();
#endif
}

// Access a device register.
static inline uint8_t io_read8(const volatile void* address) {
  return *(const volatile uint8_t*)address;
}

static inline uint32_t io_read32(const volatile void* address) {
  return *(const volatile uint32_t*)address;
}

static inline void io_write8(volatile void* address, uint8_t value) {
  *(volatile uint8_t*)address = value;
}

static inline void io_write32(volatile void* address, uint32_t value) {
  *(volatile uint32_t*)address = value;
}
