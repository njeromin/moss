#include <memory/kmem_cache.h>

#include <common/memory.h>
#include <memory/pmm.h>
#include <sync/spinlock.h>

int kmem_cache_init(struct kmem_cache* cache, const char* name,
                    size_t item_size) {
  if (cache == NULL || kmem_layout_init(&cache->layout, item_size) != 0) {
    return -1;
  }
  cache->name = name;
  cache->in_use = 0;
  cache->slabs = NULL;
  spinlock_init(&cache->lock);
  return 0;
}

void* kmem_cache_alloc(struct kmem_cache* cache) {
  if (cache == NULL) {
    return NULL;
  }
  bool irq = spin_lock_irqsave(&cache->lock);
  void* item = kmem_slab_alloc(&cache->layout, &cache->slabs);
  uintptr_t page;
  if (item == NULL && pmm_alloc(1, &page) == PMM_OK) {
    kmem_slab_add(&cache->layout, &cache->slabs, page);
    item = kmem_slab_alloc(&cache->layout, &cache->slabs);
  }
  if (item != NULL) {
    cache->in_use++;
  }
  spin_unlock_irqrestore(&cache->lock, irq);
  return item;
}

void* kmem_cache_zalloc(struct kmem_cache* cache) {
  void* item = kmem_cache_alloc(cache);
  if (item != NULL) {
    memory_set(item, 0, cache->layout.item_size);
  }
  return item;
}

int kmem_cache_free(struct kmem_cache* cache, void* item) {
  if (cache == NULL) {
    return -1;
  }
  bool irq = spin_lock_irqsave(&cache->lock);
  struct kmem_slab* empty;
  int result = kmem_slab_free(&cache->layout, &cache->slabs, item, &empty);
  if (result == 0) {
    cache->in_use--;
  }
  // Keep the last slab, so that using a single item is cheap.
  if (empty != NULL && (empty->prev != NULL || empty->next != NULL)) {
    pmm_free(kmem_slab_remove(&cache->slabs, empty), 1);
  }
  spin_unlock_irqrestore(&cache->lock, irq);
  return result;
}

int kmem_cache_destroy(struct kmem_cache* cache) {
  if (cache == NULL) {
    return -1;
  }
  bool irq = spin_lock_irqsave(&cache->lock);
  int result = cache->in_use == 0 ? 0 : -2;
  while (result == 0 && cache->slabs != NULL) {
    pmm_free(kmem_slab_remove(&cache->slabs, cache->slabs), 1);
  }
  spin_unlock_irqrestore(&cache->lock, irq);
  return result;
}
