#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <arch/memory/paging.h>

// Physical memory which the frame allocator does not own, such as device
// registers. Ranges are immutable and permanent, so capabilities may share one
// without counting references.
struct memory_range {
  phys_addr_t phys;
  size_t size;
};

// The pages containing a range, which are what gets mapped.
phys_addr_t memory_range_first_page(const struct memory_range* range);
size_t memory_range_mapped_size(const struct memory_range* range);

// Whether an address is in RAM, as opposed to device registers.
bool memory_range_is_ram(phys_addr_t phys);

// Describe firmware-provided data in reserved RAM. Mapping it also exposes the
// rest of its first and last page. Returns NULL on failure.
struct memory_range* memory_range_create(phys_addr_t phys, size_t size);
// Describe page-aligned device registers, rejecting anything containing RAM.
struct memory_range* memory_range_create_device(phys_addr_t phys, size_t size);
