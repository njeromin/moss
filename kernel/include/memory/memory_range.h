#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <arch/memory/paging.h>
#include <proc/capabilities.h>

// Physical memory which the frame allocator does not own, such as device
// registers. A capability stores the whole range, so copying, splitting and
// deleting ranges needs no allocation or reference counting.
struct memory_range {
  phys_addr_t phys;
  size_t size;  // Zero means that there is no range.
};

struct capability memory_range_to_cap(struct memory_range range,
                                      uint8_t rights);
struct memory_range memory_range_from_cap(const struct capability* cap);

// The pages containing a range, which are what gets mapped.
phys_addr_t memory_range_first_page(struct memory_range range);
size_t memory_range_mapped_size(struct memory_range range);

// Whether an address is in RAM, as opposed to device registers.
bool memory_range_is_ram(phys_addr_t phys);

// Whether a range is whole pages containing no RAM, as device registers must be.
bool memory_range_is_device(struct memory_range range);

// Take a page-aligned part of a range. Fails if it is not entirely inside.
bool memory_range_slice(struct memory_range range, size_t offset, size_t size,
                        struct memory_range* out);
