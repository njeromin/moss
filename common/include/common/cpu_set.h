#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// CPUs which a task may run on, by number. Start with an empty set, { 0 }.
#define CPU_SET_MAX_CPUS 1024
#define CPU_SET_MASK_BITS 64

struct cpu_set {
  uint64_t masks[CPU_SET_MAX_CPUS / CPU_SET_MASK_BITS];
};

static inline void cpu_set_add(struct cpu_set* set, size_t cpu) {
  if (cpu < CPU_SET_MAX_CPUS) {
    set->masks[cpu / CPU_SET_MASK_BITS] |= 1ULL << (cpu % CPU_SET_MASK_BITS);
  }
}

static inline bool cpu_set_contains(const struct cpu_set* set, size_t cpu) {
  return cpu < CPU_SET_MAX_CPUS &&
         ((set->masks[cpu / CPU_SET_MASK_BITS] >> (cpu % CPU_SET_MASK_BITS)) &
          1) != 0;
}
