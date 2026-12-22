#pragma once

#include <stdbool.h>
#include <stdint.h>

// An inclusive range of I/O virtual addresses, linked into its space. The
// owner provides the storage and keeps it in place until iova_release().
struct iova_range {
  uint64_t start;
  uint64_t last;
  struct iova_range* next;
};

// Ranges in use, sorted by start. The caller serialises access.
struct iova_space {
  uint64_t last;
  struct iova_range* head;
};

// Exclude the range already described by range->start and range->last.
// Reservations may overlap each other but must precede all allocations.
void iova_reserve(struct iova_space* space, struct iova_range* range);

// Allocate the lowest free range. size must be nonzero and alignment a power of
// two. The first `alignment` addresses are never used, so zero is not returned.
bool iova_alloc(struct iova_space* space, uint64_t size, uint64_t alignment,
                struct iova_range* range);
void iova_release(struct iova_space* space, struct iova_range* range);
