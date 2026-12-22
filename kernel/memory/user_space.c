#include <memory/user_space.h>

#include <common/syscall.h>
#include <memory/kmem_cache.h>

struct user_mapping {
  virt_addr_t start;
  size_t size;
  struct frame_object* frame;  // NULL for memory which is never freed.
  struct user_mapping* next;
};

static struct kmem_cache mapping_cache;

int init_user_spaces(void) {
  return kmem_cache_init(&mapping_cache, "user_mapping",
                         sizeof(struct user_mapping));
}

enum vmm_status user_space_create(struct user_space* space) {
  spinlock_init(&space->lock);
  space->mappings = NULL;
  return vmm_create_space(&space->vmm);
}

// The memory must no longer be reachable through these mappings.
static void free_mappings(struct user_mapping* mapping) {
  while (mapping != NULL) {
    struct user_mapping* next = mapping->next;
    if (mapping->frame != NULL) {
      frame_release(mapping->frame);
    }
    kmem_cache_free(&mapping_cache, mapping);
    mapping = next;
  }
}

void user_space_destroy(struct user_space* space) {
  vmm_destroy_space(&space->vmm);
  free_mappings(space->mappings);
  space->mappings = NULL;
}

// Find the link to the first mapping which ends after an address.
static struct user_mapping** find_link(struct user_space* space,
                                       virt_addr_t virt) {
  struct user_mapping** link = &space->mappings;
  while (*link != NULL && (*link)->start + (*link)->size <= virt) {
    link = &(*link)->next;
  }
  return link;
}

// Where to find the memory for a mapping.
struct source {
  struct frame_object* frame;  // NULL to map a physical range instead.
  size_t offset;
  phys_addr_t phys;
};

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
               const struct source* source, size_t size, uint8_t flags) {
  struct user_mapping* mapping = kmem_cache_zalloc(&mapping_cache);
  if (mapping == NULL) {
    return SYS_ERR_NO_MEM;
  }
  int result = SYS_OK;
  bool irq = spin_lock_irqsave(&space->lock);
  struct user_mapping** link = find_link(space, virt);
  if (*link != NULL && (*link)->start < virt + size) {
    result = SYS_ERR_ALREADY_MAPPED;
  } else if (!install(&space->vmm, virt, source, size, flags)) {
    // It ran out of page tables, possibly after mapping the start of the range.
    vmm_unmap(&space->vmm, virt, size);
    result = SYS_ERR_NO_MEM;
  } else {
    if (source->frame != NULL) {
      frame_retain(source->frame);
    }
    *mapping = (struct user_mapping){
        .start = virt, .size = size, .frame = source->frame, .next = *link};
    *link = mapping;
  }
  spin_unlock_irqrestore(&space->lock, irq);
  if (result != SYS_OK) {
    kmem_cache_free(&mapping_cache, mapping);
  }
  return result;
}

int user_space_map_frame(struct user_space* space, virt_addr_t virt,
                         struct frame_view view, uint8_t flags) {
  const struct source source = {.frame = view.frame, .offset = view.offset};
  return map(space, virt, &source, view.size, flags);
}

int user_space_map_range(struct user_space* space, virt_addr_t virt,
                         phys_addr_t phys, size_t size, uint8_t flags) {
  const struct source source = {.phys = phys};
  return map(space, virt, &source, size, flags);
}

int user_space_unmap(struct user_space* space, virt_addr_t virt, size_t size) {
  bool irq = spin_lock_irqsave(&space->lock);
  struct user_mapping** link = find_link(space, virt);
  struct user_mapping* first = *link;
  struct user_mapping* last = NULL;
  virt_addr_t at = virt;
  for (struct user_mapping* mapping = first;
       mapping != NULL && mapping->start == at && at - virt < size;
       mapping = mapping->next) {
    at += mapping->size;
    last = mapping;
  }
  // Mappings are removed whole, so this never has to split a large page and
  // cannot run out of memory.
  if (last == NULL || at - virt != size ||
      vmm_unmap(&space->vmm, virt, size) != VMM_OK) {
    spin_unlock_irqrestore(&space->lock, irq);
    return SYS_ERR_INVALID_ARG;
  }
  *link = last->next;
  last->next = NULL;
  spin_unlock_irqrestore(&space->lock, irq);
  free_mappings(first);
  return SYS_OK;
}
