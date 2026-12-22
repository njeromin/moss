#pragma once

#include <stdint.h>

// Device register accesses. Writes follow all earlier memory accesses; reads
// complete before any later memory access.
static inline void mmio_write32(uintptr_t addr, uint32_t value) {
  __asm__ volatile("fence rw, o" ::: "memory");
  *(volatile uint32_t*)addr = value;
}

static inline void mmio_write64(uintptr_t addr, uint64_t value) {
  __asm__ volatile("fence rw, o" ::: "memory");
  *(volatile uint64_t*)addr = value;
}

static inline uint32_t mmio_read32(uintptr_t addr) {
  uint32_t value = *(volatile uint32_t*)addr;
  __asm__ volatile("fence i, rw" ::: "memory");
  return value;
}

static inline uint64_t mmio_read64(uintptr_t addr) {
  uint64_t value = *(volatile uint64_t*)addr;
  __asm__ volatile("fence i, rw" ::: "memory");
  return value;
}
