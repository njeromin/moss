#include <memory/user_space.h>

#include <common/syscall.h>
#include <memory/budget.h>
#include <memory/pmm.h>

// Addresses are picked from this area, which is above the segments of programs and
// below the stacks of threads.
#define PICK_START 0x1000000000ULL
#define PICK_END 0x2000000000ULL
// A larger range can be mapped with fewer entries if it is aligned to this.
#define LARGE_PAGE_SIZE (2UL * 1024 * 1024)

struct user_mapping {
  struct rb_node node;  // The key is the start address.
  size_t size;
  // Space before this in the area above, starting a page after the previous
  // mapping, so that running off the end of a mapping is likely to fault.
  size_t gap;
  size_t largest_gap;          // Of this one and those below it in the tree.
  struct frame_object* frame;  // NULL for memory which is never freed.
  struct user_mapping* next;   // While waiting to be freed.
};

_Static_assert(offsetof(struct user_mapping, node) == 0,
               "a node can be converted to its mapping");

static struct budget_cache mapping_cache;

int init_user_spaces(void) {
  return budget_cache_init(&mapping_cache, sizeof(struct user_mapping));
}

static size_t largest_gap(const struct rb_node* node) {
  return node != NULL ? ((const struct user_mapping*)node)->largest_gap : 0;
}

static void update_largest_gap(struct rb_node* node) {
  struct user_mapping* mapping = (struct user_mapping*)node;
  mapping->largest_gap = mapping->gap;
  for (int side = 0; side < 2; ++side) {
    size_t below = largest_gap(node->child[side]);
    if (below > mapping->largest_gap) {
      mapping->largest_gap = below;
    }
  }
}

enum vmm_status user_space_create(struct user_space* space,
                                  struct memory_budget* budget) {
  spinlock_init(&space->lock);
  space->closed = false;
  space->mappings = (struct rb_tree){.update = update_largest_gap};
  space->vmm.budget = budget;
  return vmm_create_space(&space->vmm);
}

// The memory must no longer be reachable through these mappings.
static void free_mappings(struct memory_budget* budget,
                          struct user_mapping* mapping) {
  while (mapping != NULL) {
    struct user_mapping* next = mapping->next;
    if (mapping->frame != NULL) {
      frame_release(mapping->frame);
    }
    budget_free(budget, &mapping_cache, mapping);
    mapping = next;
  }
}

void user_space_destroy(struct user_space* space) {
  bool irq = spin_lock_irqsave(&space->lock);
  space->closed = true;
  spin_unlock_irqrestore(&space->lock, irq);
  vmm_destroy_space(&space->vmm);
  struct user_mapping* removed = NULL;
  while (space->mappings.root != NULL) {
    struct user_mapping* mapping = (struct user_mapping*)space->mappings.root;
    rb_remove(&space->mappings, &mapping->node);
    mapping->next = removed;
    removed = mapping;
  }
  free_mappings(space->vmm.budget, removed);
}

static bool is_free(const struct user_space* space, virt_addr_t virt,
                    size_t size) {
  // Mappings do not overlap, so if any reaches into the range, the last one which
  // starts before its end does.
  const struct user_mapping* last = (const struct user_mapping*)rb_find_last(
      &space->mappings, virt + size - 1);
  return last == NULL || last->node.key + last->size <= virt;
}

// Where to find the memory for a mapping.
struct source {
  struct frame_object* frame;  // NULL to map a physical range instead.
  size_t offset;
  phys_addr_t phys;
};

// Where the part of the area after a mapping starts. NULL stands for no mapping.
static virt_addr_t area_after(const struct rb_node* node) {
  virt_addr_t start =
      node != NULL ? node->key + ((const struct user_mapping*)node)->size +
                         PMM_FRAME_SIZE
                   : 0;
  return start > PICK_START ? start : PICK_START;
}

// Where the part of the area before an address ends.
static virt_addr_t area_before(virt_addr_t virt) {
  return virt < PICK_END ? virt : PICK_END;
}

static size_t gap_after(const struct rb_node* previous, virt_addr_t end) {
  virt_addr_t start = area_after(previous);
  end = area_before(end);
  return end > start ? end - start : 0;
}

// Find the first gap which is certain to be large enough.
static bool pick_address(const struct user_space* space, size_t size,
                         virt_addr_t* virt) {
  if (size > PICK_END - PICK_START) {
    return false;
  }
  size_t alignment = size >= LARGE_PAGE_SIZE ? LARGE_PAGE_SIZE : PMM_FRAME_SIZE;
  // Aligning the start skips at most this much less a page, which is left for the
  // unused page at the end.
  size_t needed = size + alignment;
  virt_addr_t start;
  const struct rb_node* node = space->mappings.root;
  if (largest_gap(node) >= needed) {
    for (;;) {
      const struct user_mapping* mapping = (const struct user_mapping*)node;
      if (largest_gap(node->child[0]) >= needed) {
        node = node->child[0];
      } else if (mapping->gap >= needed) {
        start = area_before(node->key) - mapping->gap;
        break;
      } else {
        node = node->child[1];
      }
    }
  } else {
    // Only the space after the last mapping is left.
    node = rb_find_last(&space->mappings, UINTPTR_MAX);
    if (gap_after(node, PICK_END) < needed) {
      return false;
    }
    start = area_after(node);
  }
  *virt = (start + alignment - 1) & ~(virt_addr_t)(alignment - 1);
  return true;
}

static void add_mapping(struct user_space* space,
                        struct user_mapping* mapping) {
  virt_addr_t start = mapping->node.key;
  mapping->gap =
      gap_after(rb_find_last(&space->mappings, start), area_before(start));
  rb_insert(&space->mappings, &mapping->node);
  struct rb_node* next = rb_next(&mapping->node);
  if (next != NULL) {
    ((struct user_mapping*)next)->gap = gap_after(&mapping->node, next->key);
    rb_changed(&space->mappings, next);
  }
}

static void remove_mapping(struct user_space* space,
                           struct user_mapping* mapping) {
  struct rb_node* next = rb_next(&mapping->node);
  rb_remove(&space->mappings, &mapping->node);
  if (next != NULL) {
    ((struct user_mapping*)next)->gap =
        gap_after(rb_find_last(&space->mappings, next->key - 1), next->key);
    rb_changed(&space->mappings, next);
  }
}

static bool install(struct vmm_space* vmm, virt_addr_t virt,
                    const struct source* source, size_t size, uint8_t flags) {
  if (source->frame == NULL) {
    return vmm_map(vmm, virt, source->phys, size, flags) == VMM_OK;
  }
  struct frame_cursor cursor = frame_range(source->frame, source->offset, size);
  phys_addr_t phys;
  size_t part;
  while ((part = frame_next(&cursor, &phys)) != 0) {
    if (vmm_map(vmm, virt, phys, part, flags) != VMM_OK) {
      return false;
    }
    virt += part;
  }
  return true;
}

static int map(struct user_space* space, virt_addr_t virt,
               const struct source* source, size_t size, uint8_t flags,
               virt_addr_t* mapped) {
  struct user_mapping* mapping =
      budget_zalloc(space->vmm.budget, &mapping_cache);
  if (mapping == NULL) {
    return SYS_ERR_NO_MEM;
  }
  int result = SYS_OK;
  bool irq = spin_lock_irqsave(&space->lock);
  if (space->closed) {
    result = SYS_ERR_INVALID_CAP;
  } else if (virt == VADDR_ANY && !pick_address(space, size, &virt)) {
    result = SYS_ERR_NO_MEM;
  } else if (!is_free(space, virt, size)) {
    result = SYS_ERR_ALREADY_MAPPED;
  } else if (!install(&space->vmm, virt, source, size, flags)) {
    // It ran out of page tables, possibly after mapping the start of the range.
    vmm_unmap(&space->vmm, virt, size);
    result = SYS_ERR_NO_MEM;
  } else {
    if (source->frame != NULL) {
      frame_retain(source->frame);
    }
    mapping->node.key = virt;
    mapping->size = size;
    mapping->frame = source->frame;
    add_mapping(space, mapping);
    if (mapped != NULL) {
      *mapped = virt;
    }
  }
  spin_unlock_irqrestore(&space->lock, irq);
  if (result != SYS_OK) {
    budget_free(space->vmm.budget, &mapping_cache, mapping);
  }
  return result;
}

int user_space_map_frame(struct user_space* space, virt_addr_t virt,
                         struct frame_view view, uint8_t flags,
                         virt_addr_t* mapped) {
  const struct source source = {.frame = view.frame, .offset = view.offset};
  return map(space, virt, &source, view.size, flags, mapped);
}

int user_space_map_range(struct user_space* space, virt_addr_t virt,
                         phys_addr_t phys, size_t size, uint8_t flags,
                         virt_addr_t* mapped) {
  const struct source source = {.phys = phys};
  return map(space, virt, &source, size, flags, mapped);
}

int user_space_unmap(struct user_space* space, virt_addr_t virt, size_t size) {
  bool irq = spin_lock_irqsave(&space->lock);
  if (space->closed) {
    spin_unlock_irqrestore(&space->lock, irq);
    return SYS_ERR_INVALID_CAP;
  }
  size_t covered = 0;
  for (struct rb_node* node = rb_find(&space->mappings, virt);
       node != NULL && node->key == virt + covered && covered < size;
       node = rb_next(node)) {
    covered += ((struct user_mapping*)node)->size;
  }
  // Mappings are removed whole, so this never has to split a large page and
  // cannot run out of memory.
  if (covered == 0 || covered != size ||
      vmm_unmap(&space->vmm, virt, size) != VMM_OK) {
    spin_unlock_irqrestore(&space->lock, irq);
    return SYS_ERR_INVALID_ARG;
  }
  struct user_mapping* removed = NULL;
  for (size_t done = 0; done < size;) {
    struct user_mapping* mapping =
        (struct user_mapping*)rb_find(&space->mappings, virt + done);
    done += mapping->size;
    remove_mapping(space, mapping);
    mapping->next = removed;
    removed = mapping;
  }
  spin_unlock_irqrestore(&space->lock, irq);
  free_mappings(space->vmm.budget, removed);
  return SYS_OK;
}
