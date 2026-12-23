#pragma once

// Pages divided into items of one size. A pool is a list of those with free items.
// This has no locks: the owner of a pool must serialise its use.

#include <stddef.h>
#include <stdint.h>

// Placed at the start of a page, with the items after it.
struct kmem_slab {
  struct kmem_slab** pool;
  void* free_list;
  size_t untouched;  // Items at the end which are not in the list yet.
  size_t in_use;
  struct kmem_slab* prev;
  struct kmem_slab* next;
};

struct kmem_layout {
  size_t item_size;
  size_t items_per_slab;
};

// Fails if an item does not fit into a page.
int kmem_layout_init(struct kmem_layout* layout, size_t item_size);

// Returns NULL if the pool has no free items. Then add a page and try again.
void* kmem_slab_alloc(const struct kmem_layout* layout,
                      struct kmem_slab** pool);
void kmem_slab_add(const struct kmem_layout* layout, struct kmem_slab** pool,
                   uintptr_t page_phys);
// Fails if the item is not from this pool. Sets out_empty to its slab if that has
// no other items, or to NULL.
int kmem_slab_free(const struct kmem_layout* layout, struct kmem_slab** pool,
                   void* item, struct kmem_slab** out_empty);
// Take an empty slab out of its pool, and return its page.
uintptr_t kmem_slab_remove(struct kmem_slab** pool, struct kmem_slab* slab);
