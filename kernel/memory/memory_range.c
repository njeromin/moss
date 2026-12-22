#include <memory/memory_range.h>

#include <stdbool.h>
#include <asm/paging_info.h>
#include <common/memory.h>
#include <memory/kmem_cache.h>
#include <memory/memory_map.h>

static struct kmem_cache range_cache;
static bool cache_ready;

phys_addr_t memory_range_first_page(const struct memory_range* range) {
  return align_down(range->phys, PAGE_SIZE);
}

size_t memory_range_mapped_size(const struct memory_range* range) {
  return align_up(range->phys + range->size, PAGE_SIZE) -
         memory_range_first_page(range);
}

// Ranges are only created at boot, on one CPU.
struct memory_range* memory_range_create(phys_addr_t phys, size_t size) {
  if (size == 0 || size > UINTPTR_MAX - PAGE_SIZE - phys) {
    return NULL;
  }
  if (!cache_ready) {
    if (kmem_cache_init(&range_cache, "memory_range",
                        sizeof(struct memory_range)) != 0) {
      return NULL;
    }
    cache_ready = true;
  }
  struct memory_range* range = kmem_cache_zalloc(&range_cache);
  if (range != NULL) {
    range->phys = phys;
    range->size = size;
  }
  return range;
}

static bool overlaps(const struct memory_region* regions, size_t count,
                     phys_addr_t phys, size_t size) {
  for (size_t i = 0; i < count; ++i) {
    if (regions[i].size != 0 && phys < regions[i].offset + regions[i].size &&
        regions[i].offset < phys + size) {
      return true;
    }
  }
  return false;
}

bool memory_range_is_ram(phys_addr_t phys) {
  const struct memory_map* map = memory_map_get();
  return overlaps(map->available, map->available_count, phys, 1);
}

struct memory_range* memory_range_create_device(phys_addr_t phys, size_t size) {
  const struct memory_map* map = memory_map_get();
  if (((phys | size) & PAGE_MASK) != 0 || size > UINTPTR_MAX - phys ||
      overlaps(map->available, map->available_count, phys, size) ||
      overlaps(map->reserved, map->reserved_count, phys, size)) {
    return NULL;
  }
  return memory_range_create(phys, size);
}
