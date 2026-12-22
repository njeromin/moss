#pragma once

// Order every earlier access before every later one, for both memory and device
// registers. Compiler and thread fences only order memory.
static inline void io_fence(void) {
#if defined(__riscv)
  __asm__ volatile("fence iorw, iorw" : : : "memory");
#else
  __sync_synchronize();
#endif
}
