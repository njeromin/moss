#include <memory/kmem_slab.h>

#include <arch/memory/layout.h>
#include <common/memory.h>
#include <memory/pmm.h>

#define ITEM_ALIGNMENT 8

static uintptr_t first_item(const struct kmem_slab* slab) {
  return (uintptr_t)slab + align_up(sizeof(struct kmem_slab), ITEM_ALIGNMENT);
}

int kmem_layout_init(struct kmem_layout* layout, size_t item_size) {
  if (item_size < sizeof(void*)) {
    item_size = sizeof(void*);
  }
  size_t available =
      PMM_FRAME_SIZE - align_up(sizeof(struct kmem_slab), ITEM_ALIGNMENT);
  if (item_size > available) {
    return -1;
  }
  layout->item_size = align_up(item_size, ITEM_ALIGNMENT);
  layout->items_per_slab = available / layout->item_size;
  return layout->items_per_slab == 0 ? -1 : 0;
}

static void link_slab(struct kmem_slab** pool, struct kmem_slab* slab) {
  slab->prev = NULL;
  slab->next = *pool;
  if (slab->next != NULL) {
    slab->next->prev = slab;
  }
  *pool = slab;
}

static void unlink_slab(struct kmem_slab** pool, struct kmem_slab* slab) {
  if (slab->prev != NULL) {
    slab->prev->next = slab->next;
  } else {
    *pool = slab->next;
  }
  if (slab->next != NULL) {
    slab->next->prev = slab->prev;
  }
}

void* kmem_slab_alloc(const struct kmem_layout* layout,
                      struct kmem_slab** pool) {
  struct kmem_slab* slab = *pool;
  if (slab == NULL) {
    return NULL;
  }
  void* item = slab->free_list;
  if (item != NULL) {
    slab->free_list = *(void**)item;
  } else {
    size_t index = layout->items_per_slab - slab->untouched--;
    item = (void*)(first_item(slab) + index * layout->item_size);
  }
  if (++slab->in_use == layout->items_per_slab) {
    unlink_slab(pool, slab);
  }
  return item;
}

void kmem_slab_add(const struct kmem_layout* layout, struct kmem_slab** pool,
                   uintptr_t page_phys) {
  struct kmem_slab* slab = (struct kmem_slab*)arch_phys_to_virt(page_phys);
  slab->pool = pool;
  slab->free_list = NULL;
  slab->untouched = layout->items_per_slab;
  slab->in_use = 0;
  link_slab(pool, slab);
}

int kmem_slab_free(const struct kmem_layout* layout, struct kmem_slab** pool,
                   void* item, struct kmem_slab** out_empty) {
  *out_empty = NULL;
  if (item == NULL) {
    return -1;
  }
  struct kmem_slab* slab =
      (struct kmem_slab*)align_down((uintptr_t)item, PMM_FRAME_SIZE);
  if (slab->pool != pool) {
    return -3;
  }
  if ((uintptr_t)item < first_item(slab) ||
      ((uintptr_t)item - first_item(slab)) % layout->item_size != 0) {
    return -2;
  }
  if (slab->in_use == layout->items_per_slab) {
    link_slab(pool, slab);
  }
  *(void**)item = slab->free_list;
  slab->free_list = item;
  if (--slab->in_use == 0) {
    *out_empty = slab;
  }
  return 0;
}

uintptr_t kmem_slab_remove(struct kmem_slab** pool, struct kmem_slab* slab) {
  unlink_slab(pool, slab);
  slab->pool = NULL;
  return arch_virt_to_phys((uintptr_t)slab);
}
