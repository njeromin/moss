#include <memory/memory_range.h>

#include <asm/paging_info.h>
#include <common/memory.h>
#include <memory/memory_map.h>

struct capability memory_range_to_cap(struct memory_range range,
                                      uint8_t rights) {
  return (struct capability){
      .type = CAP_TYPE_MEMORY_RANGE,
      .rights = rights,
      .badge = range.size,
      .object = (void*)range.phys,
  };
}

struct memory_range memory_range_from_cap(const struct capability* cap) {
  return (struct memory_range){
      .phys = (phys_addr_t)cap->object,
      .size = (size_t)cap->badge,
  };
}

phys_addr_t memory_range_first_page(struct memory_range range) {
  return align_down(range.phys, PAGE_SIZE);
}

size_t memory_range_mapped_size(struct memory_range range) {
  return align_up(range.phys + range.size, PAGE_SIZE) -
         memory_range_first_page(range);
}

static bool overlaps(const struct memory_region* regions, size_t count,
                     struct memory_range range) {
  for (size_t i = 0; i < count; ++i) {
    if (regions[i].size != 0 &&
        range.phys < regions[i].offset + regions[i].size &&
        regions[i].offset < range.phys + range.size) {
      return true;
    }
  }
  return false;
}

bool memory_range_is_ram(phys_addr_t phys) {
  const struct memory_map* map = memory_map_get();
  struct memory_range byte = {.phys = phys, .size = 1};
  return overlaps(map->available, map->available_count, byte);
}

bool memory_range_is_device(struct memory_range range) {
  const struct memory_map* map = memory_map_get();
  return range.size != 0 && ((range.phys | range.size) & PAGE_MASK) == 0 &&
         range.size <= UINTPTR_MAX - range.phys &&
         !overlaps(map->available, map->available_count, range) &&
         !overlaps(map->reserved, map->reserved_count, range);
}

bool memory_range_slice(struct memory_range range, size_t offset, size_t size,
                        struct memory_range* out) {
  if (size == 0 || ((range.phys | offset | size) & PAGE_MASK) != 0 ||
      offset > range.size || size > range.size - offset) {
    return false;
  }
  *out = (struct memory_range){.phys = range.phys + offset, .size = size};
  return true;
}
