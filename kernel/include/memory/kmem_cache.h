#pragma once

// Kernel fixed-size object cache allocator (kmem_cache), for what the kernel needs
// itself. Use a budget_cache for what processes make it allocate.

#include <stddef.h>
#include <memory/kmem_slab.h>
#include <sync/spinlock.h>

struct kmem_cache {
  const char* name;
  struct kmem_layout layout;
  size_t in_use;
  struct kmem_slab* slabs;  // At most one of them is empty.
  struct spinlock lock;
};

int kmem_cache_init(struct kmem_cache* cache, const char* name,
                    size_t item_size);
void* kmem_cache_alloc(struct kmem_cache* cache);
void* kmem_cache_zalloc(struct kmem_cache* cache);
int kmem_cache_free(struct kmem_cache* cache, void* item);
int kmem_cache_destroy(struct kmem_cache* cache);
