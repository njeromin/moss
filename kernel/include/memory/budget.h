#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <memory/kmem_slab.h>
#include <memory/pmm.h>

// Limits the memory of a process, in bytes. Whatever a process makes the kernel
// allocate is charged to its budget, and stays charged until it is freed, even if
// the process ends first.
//
// Pages are never shared between budgets, and are charged whole, so that what is
// charged is what is really in use.
//
// Budgets form a tree. One counts against the budget it was made from as whichever
// is larger, what is reserved for it or what it uses. So memory within the
// reservation is always available to it, and more has to be available above too.
// How many kinds of small object can be charged.
#define MEMORY_BUDGET_CACHES 16

struct memory_budget {
  struct memory_budget* parent;
  size_t reserved;
  size_t limit;
  size_t used;  // Includes budgets made from this one.
  bool closed;
  // An empty page which is still charged, or zero. Small objects are often allocated
  // and freed one at a time, which would otherwise need a new page each time. It
  // is given up before refusing to charge anything here or below.
  uintptr_t spare;
  // Its own slabs for each budget_cache.
  struct kmem_slab* pools[MEMORY_BUDGET_CACHES];
};

// Small objects of one kind, which are charged to budgets.
struct budget_cache {
  struct kmem_layout layout;
  size_t index;
  struct kmem_slab* uncharged;
};

struct memory_budget_info {
  size_t used;  // Without its spare page, but with those of budgets below.
  size_t reserved;
  size_t limit;
  size_t available;  // What can still be charged, given all budgets above too.
};

int init_memory_budgets(void);
// Lasts forever. Fails if there are too many, or if an item is larger than a page.
int budget_cache_init(struct budget_cache* cache, size_t item_size);

// The budget which all others are made from. It has no limit until all memory
// which is still free is handed over to it, less some for the kernel.
struct memory_budget* memory_budget_root(void);
void memory_budget_limit_root(void);

// Returns NULL if the reservation is not available, or is above the limit.
struct memory_budget* memory_budget_create(struct memory_budget* parent,
                                           size_t reserved, size_t limit);
// Give up the reservation. The budget is freed once nothing is charged to it,
// which may be at once.
void memory_budget_close(struct memory_budget* budget);
struct memory_budget_info memory_budget_get(const struct memory_budget* budget);

// In all of these, NULL stands for memory which is not charged to anyone.

bool memory_budget_charge(struct memory_budget* budget, size_t size);
// The budget must not be used afterwards, unless something keeps it.
void memory_budget_uncharge(struct memory_budget* budget, size_t size);

// Allocate and charge at once. Free with the same budget.
enum pmm_result budget_pmm_alloc(struct memory_budget* budget, size_t frames,
                                 uintptr_t* out_ptr);
void budget_pmm_free(struct memory_budget* budget, uintptr_t base,
                     size_t frames);
void* budget_zalloc(struct memory_budget* budget, struct budget_cache* cache);
int budget_free(struct memory_budget* budget, struct budget_cache* cache,
                void* item);
