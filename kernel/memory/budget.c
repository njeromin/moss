#include <memory/budget.h>

#include <stdint.h>
#include <common/memory.h>
#include <sync/spinlock.h>

// Kept back for what the kernel allocates for itself.
#define KERNEL_SHARE 64

static struct budget_cache budget_cache;
static size_t cache_count;
// Protects every budget and what is allocated from it, as most changes affect
// several. Taken last, except for the lock of the page allocator.
static struct spinlock budget_lock = SPINLOCK_INIT;
static struct memory_budget root = {.limit = SIZE_MAX};

int init_memory_budgets(void) {
  return budget_cache_init(&budget_cache, sizeof(struct memory_budget));
}

int budget_cache_init(struct budget_cache* cache, size_t item_size) {
  if (kmem_layout_init(&cache->layout, item_size) != 0) {
    return -1;
  }
  cache->index = __atomic_fetch_add(&cache_count, 1, __ATOMIC_RELAXED);
  cache->uncharged = NULL;
  return cache->index < MEMORY_BUDGET_CACHES ? 0 : -1;
}

struct memory_budget* memory_budget_root(void) {
  return &root;
}

void memory_budget_limit_root(void) {
  size_t free = pmm_free_count();
  bool irq = spin_lock_irqsave(&budget_lock);
  root.limit = root.used + (free - free / KERNEL_SHARE) * PMM_FRAME_SIZE;
  spin_unlock_irqrestore(&budget_lock, irq);
}

// What a budget counts for in its parent, besides the page with its structure.
static size_t share(const struct memory_budget* budget, size_t used) {
  return used > budget->reserved ? used : budget->reserved;
}

static bool try_charge_locked(struct memory_budget* budget, size_t size) {
  // Check every level first, so that there is nothing to undo.
  size_t added = size;
  for (const struct memory_budget* at = budget; at != NULL && added != 0;
       at = at->parent) {
    if (added > at->limit - at->used) {
      return false;
    }
    added = share(at, at->used + added) - share(at, at->used);
  }
  added = size;
  for (struct memory_budget* at = budget; at != NULL && added != 0;
       at = at->parent) {
    size_t before = share(at, at->used);
    at->used += added;
    added = share(at, at->used) - before;
  }
  return true;
}

static void uncharge_locked(struct memory_budget* budget, size_t size) {
  for (; budget != NULL && size != 0; budget = budget->parent) {
    size_t before = share(budget, budget->used);
    budget->used -= size;
    size = before - share(budget, budget->used);
  }
}

static void release_spare_locked(struct memory_budget* budget) {
  if (budget->spare != 0) {
    pmm_free(budget->spare, 1);
    budget->spare = 0;
    uncharge_locked(budget, PMM_FRAME_SIZE);
  }
}

static bool charge_locked(struct memory_budget* budget, size_t size) {
  if (try_charge_locked(budget, size)) {
    return true;
  }
  for (struct memory_budget* at = budget; at != NULL; at = at->parent) {
    release_spare_locked(at);
  }
  return try_charge_locked(budget, size);
}

static struct kmem_slab** get_pool(struct memory_budget* budget,
                                   struct budget_cache* cache) {
  return budget != NULL ? &budget->pools[cache->index] : &cache->uncharged;
}

static void* alloc_locked(struct memory_budget* budget,
                          struct budget_cache* cache) {
  struct kmem_slab** pool = get_pool(budget, cache);
  void* item = kmem_slab_alloc(&cache->layout, pool);
  if (item != NULL) {
    return item;
  }
  uintptr_t page;
  if (budget != NULL && budget->spare != 0) {
    page = budget->spare;
    budget->spare = 0;
  } else if (!charge_locked(budget, PMM_FRAME_SIZE)) {
    return NULL;
  } else if (pmm_alloc(1, &page) != PMM_OK) {
    uncharge_locked(budget, PMM_FRAME_SIZE);
    return NULL;
  }
  kmem_slab_add(&cache->layout, pool, page);
  return kmem_slab_alloc(&cache->layout, pool);
}

static int free_locked(struct memory_budget* budget, struct budget_cache* cache,
                       void* item) {
  struct kmem_slab** pool = get_pool(budget, cache);
  struct kmem_slab* empty;
  int result = kmem_slab_free(&cache->layout, pool, item, &empty);
  if (empty != NULL) {
    uintptr_t page = kmem_slab_remove(pool, empty);
    if (budget != NULL && !budget->closed && budget->spare == 0) {
      budget->spare = page;
    } else {
      pmm_free(page, 1);
      uncharge_locked(budget, PMM_FRAME_SIZE);
    }
  }
  return result;
}

// Free a budget which is no longer needed, and those above which only it kept.
static void free_unused_locked(struct memory_budget* budget) {
  while (budget->closed && budget->used == 0) {
    struct memory_budget* parent = budget->parent;
    free_locked(parent, &budget_cache, budget);
    budget = parent;
  }
}

struct memory_budget* memory_budget_create(struct memory_budget* parent,
                                           size_t reserved, size_t limit) {
  if (reserved > limit) {
    return NULL;
  }
  bool irq = spin_lock_irqsave(&budget_lock);
  struct memory_budget* budget = alloc_locked(parent, &budget_cache);
  if (budget != NULL && !charge_locked(parent, reserved)) {
    free_locked(parent, &budget_cache, budget);
    budget = NULL;
  }
  if (budget != NULL) {
    memory_set(budget, 0, sizeof(*budget));
    budget->parent = parent;
    budget->reserved = reserved;
    budget->limit = limit;
  }
  spin_unlock_irqrestore(&budget_lock, irq);
  return budget;
}

void memory_budget_close(struct memory_budget* budget) {
  bool irq = spin_lock_irqsave(&budget_lock);
  // The root is never freed.
  if (budget->parent != NULL) {
    release_spare_locked(budget);
    size_t before = share(budget, budget->used);
    budget->reserved = 0;
    budget->closed = true;
    uncharge_locked(budget->parent, before - share(budget, budget->used));
    free_unused_locked(budget);
  }
  spin_unlock_irqrestore(&budget_lock, irq);
}

static size_t available_locked(const struct memory_budget* budget) {
  size_t available = SIZE_MAX;
  // What is reserved below a level is already counted in it.
  size_t counted = 0;
  for (; budget != NULL; budget = budget->parent) {
    size_t room = budget->limit - budget->used;
    if (room < available && counted < available - room) {
      available = room + counted;
    }
    size_t unused =
        budget->reserved > budget->used ? budget->reserved - budget->used : 0;
    counted = unused < SIZE_MAX - counted ? counted + unused : SIZE_MAX;
  }
  return available;
}

struct memory_budget_info
memory_budget_get(const struct memory_budget* budget) {
  bool irq = spin_lock_irqsave(&budget_lock);
  struct memory_budget_info info = {
      .used = budget->used - (budget->spare != 0 ? PMM_FRAME_SIZE : 0),
      .reserved = budget->reserved,
      .limit = budget->limit,
      .available = available_locked(budget)};
  spin_unlock_irqrestore(&budget_lock, irq);
  return info;
}

bool memory_budget_charge(struct memory_budget* budget, size_t size) {
  if (budget == NULL) {
    return true;
  }
  bool irq = spin_lock_irqsave(&budget_lock);
  bool charged = charge_locked(budget, size);
  spin_unlock_irqrestore(&budget_lock, irq);
  return charged;
}

void memory_budget_uncharge(struct memory_budget* budget, size_t size) {
  if (budget == NULL) {
    return;
  }
  bool irq = spin_lock_irqsave(&budget_lock);
  uncharge_locked(budget, size);
  free_unused_locked(budget);
  spin_unlock_irqrestore(&budget_lock, irq);
}

enum pmm_result budget_pmm_alloc(struct memory_budget* budget, size_t frames,
                                 uintptr_t* out_ptr) {
  if (frames > SIZE_MAX / PMM_FRAME_SIZE ||
      !memory_budget_charge(budget, frames * PMM_FRAME_SIZE)) {
    return PMM_ERROR_NO_FREE_FRAME;
  }
  enum pmm_result result = pmm_alloc(frames, out_ptr);
  if (result != PMM_OK) {
    memory_budget_uncharge(budget, frames * PMM_FRAME_SIZE);
  }
  return result;
}

void budget_pmm_free(struct memory_budget* budget, uintptr_t base,
                     size_t frames) {
  if (pmm_free(base, frames) == PMM_OK) {
    memory_budget_uncharge(budget, frames * PMM_FRAME_SIZE);
  }
}

void* budget_zalloc(struct memory_budget* budget, struct budget_cache* cache) {
  bool irq = spin_lock_irqsave(&budget_lock);
  void* item = alloc_locked(budget, cache);
  spin_unlock_irqrestore(&budget_lock, irq);
  if (item != NULL) {
    memory_set(item, 0, cache->layout.item_size);
  }
  return item;
}

int budget_free(struct memory_budget* budget, struct budget_cache* cache,
                void* item) {
  bool irq = spin_lock_irqsave(&budget_lock);
  int result = free_locked(budget, cache, item);
  if (budget != NULL) {
    free_unused_locked(budget);
  }
  spin_unlock_irqrestore(&budget_lock, irq);
  return result;
}
