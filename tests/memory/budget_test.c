/* Checks memory limits against a simple model, and that what is charged for small
 objects is what they really take. Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Itests/dma/include -Itests/dma \
 -Ikernel/include -Icommon/include tests/memory/budget_test.c \
 kernel/memory/budget.c kernel/memory/kmem_cache.c kernel/memory/kmem_slab.c kernel/memory/pmm.c \
 common/memory.c -o /tmp/budget_test && /tmp/budget_test
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <memory/budget.h>
#include <memory/kmem_cache.h>
#include "host_stubs.h"

#define PAGE 4096
#define NODES 12
#define STEPS 300000

// What each budget should have, worked out from the whole tree every time.
static struct model {
  struct memory_budget* budget;  // NULL if free.
  int parent;                    // -1 for the root budget.
  size_t reserved, limit, charged;
  bool closed;
} nodes[NODES];

static unsigned next_random(void) {
  static unsigned state = 1;
  state = state * 1103515245 + 12345;
  return state >> 8;
}

// For the root budget and then each of the nodes.
static bool ignore_spare[NODES + 1];

static size_t model_used(int index) {
  size_t used = index < 0 ? 0 : nodes[index].charged;
  bool has_children = false;
  for (int i = 0; i < NODES; ++i) {
    if (nodes[i].budget != NULL && nodes[i].parent == index) {
      size_t child = model_used(i);
      used += child > nodes[i].reserved ? child : nodes[i].reserved;
      has_children = true;
    }
  }
  // The structures of all of them fit into one page.
  used += has_children ? PAGE : 0;
  // Whether a page is kept is not predicted, only that it is counted.
  const struct memory_budget* budget =
      index < 0 ? memory_budget_root() : nodes[index].budget;
  return used + (budget->spare != 0 && !ignore_spare[index + 1] ? PAGE : 0);
}

// What it needs, without the page which it can give up.
static size_t model_needed(int index) {
  const struct memory_budget* budget =
      index < 0 ? memory_budget_root() : nodes[index].budget;
  return model_used(index) - (budget->spare != 0 ? PAGE : 0);
}

static bool model_fits(size_t root_limit) {
  for (int i = 0; i < NODES; ++i) {
    if (nodes[i].budget != NULL && model_used(i) > nodes[i].limit) {
      return false;
    }
  }
  return model_used(-1) <= root_limit;
}

// Something may only be refused if it would not fit even without the spare pages of
// every budget which would be charged.
static bool model_could_fit(size_t root_limit, int index) {
  for (int i = index; i >= 0; i = nodes[i].parent) {
    ignore_spare[i + 1] = true;
  }
  ignore_spare[0] = true;
  bool fits = model_fits(root_limit);
  memset(ignore_spare, 0, sizeof(ignore_spare));
  return fits;
}

// Closed budgets are freed once nothing is charged to them.
static void model_free_unused(void) {
  for (bool changed = true; changed;) {
    changed = false;
    for (int i = 0; i < NODES; ++i) {
      if (nodes[i].budget != NULL && nodes[i].closed && model_used(i) == 0) {
        nodes[i].budget = NULL;
        changed = true;
      }
    }
  }
}

static void test_random(struct memory_budget* root, size_t root_limit) {
  size_t start = memory_budget_get(root).used;
  size_t within_reservation = 0;
  size_t refused = 0;
  for (int step = 0; step < STEPS; ++step) {
    int i = (int)(next_random() % NODES);
    struct model* node = &nodes[i];
    size_t size = next_random() % 20000;
    switch (next_random() % 6) {
      case 0:
        if (node->budget == NULL) {
          int parent = (int)(next_random() % (NODES + 1)) - 1;
          if (parent == i || (parent >= 0 && nodes[parent].budget == NULL)) {
            break;
          }
          size_t limit = size + next_random() % 40000;
          struct memory_budget* made = memory_budget_create(
              parent < 0 ? root : nodes[parent].budget, size, limit);
          struct model before = *node;
          *node = (struct model){.budget = made != NULL ? made : root,
                                 .parent = parent,
                                 .reserved = size,
                                 .limit = limit};
          assert(made != NULL ? model_fits(root_limit)
                              : !model_could_fit(root_limit, parent));
          if (made == NULL) {
            *node = before;
          }
        }
        break;
      case 1:
        if (node->budget != NULL && !node->closed) {
          memory_budget_close(node->budget);
          node->closed = true;
          node->reserved = 0;
          model_free_unused();
        }
        break;
      case 2:
      case 3:
      case 4:
        if (node->budget != NULL) {
          bool reserved = model_needed(i) + size <= node->reserved;
          bool charged = memory_budget_charge(node->budget, size);
          node->charged += size;
          assert(charged ? model_fits(root_limit)
                         : !model_could_fit(root_limit, i));
          assert(charged || !reserved);
          within_reservation += reserved;
          if (!charged) {
            node->charged -= size;
            ++refused;
          }
        }
        break;
      default:
        if (node->budget != NULL && node->charged != 0) {
          size_t part = next_random() % 2 ? node->charged
                                          : next_random() % node->charged + 1;
          memory_budget_uncharge(node->budget, part);
          node->charged -= part;
          model_free_unused();
        }
        break;
    }
    assert(memory_budget_get(root).used - start == model_needed(-1));
    for (int j = 0; j < NODES; ++j) {
      if (nodes[j].budget != NULL) {
        assert(memory_budget_get(nodes[j].budget).used == model_needed(j));
      }
    }
  }
  assert(within_reservation > 1000 && refused > 1000);
  for (int i = 0; i < NODES; ++i) {
    if (nodes[i].budget != NULL) {
      struct memory_budget* budget = nodes[i].budget;
      size_t charged = nodes[i].charged;
      bool closed = nodes[i].closed;
      nodes[i].charged = 0;
      if (closed && charged != 0) {
        memory_budget_uncharge(budget, charged);
      } else if (!closed) {
        memory_budget_uncharge(budget, charged);
        memory_budget_close(budget);
        nodes[i].closed = true;
        nodes[i].reserved = 0;
      }
      model_free_unused();
    }
  }
  for (int i = 0; i < NODES; ++i) {
    assert(nodes[i].budget == NULL);
  }
  assert(memory_budget_get(root).used == start);
}

// An amount which fits below but not above must not be charged anywhere, and huge
// sizes must not wrap.
static void test_refusal(struct memory_budget* root) {
  size_t start = memory_budget_get(root).used;
  struct memory_budget* top = memory_budget_create(root, 0, 3 * PAGE);
  struct memory_budget* low = memory_budget_create(top, 1000, SIZE_MAX);
  assert(top != NULL && low != NULL);
  assert(!memory_budget_charge(low, 20000));
  assert(!memory_budget_charge(low, SIZE_MAX));
  assert(memory_budget_charge(low, 500));
  assert(!memory_budget_charge(low, SIZE_MAX - 100));
  assert(memory_budget_get(low).used == 500);
  size_t available = memory_budget_get(low).available;
  assert(memory_budget_charge(low, available));
  assert(memory_budget_get(low).available == 0);
  assert(!memory_budget_charge(low, 1));
  memory_budget_uncharge(low, available);
  assert(memory_budget_get(top).used == 1000 + PAGE);
  assert(memory_budget_create(top, SIZE_MAX, SIZE_MAX) == NULL);
  assert(memory_budget_create(top, 2, 1) == NULL);
  uintptr_t phys;
  assert(budget_pmm_alloc(low, SIZE_MAX / 4096 + 2, &phys) != PMM_OK);
  // The budget above lasts as long as the one below.
  memory_budget_close(top);
  memory_budget_close(low);
  assert(memory_budget_get(top).used == 500 + PAGE);
  memory_budget_uncharge(low, 500);
  assert(memory_budget_get(root).used == start);
}

#define OWNERS 3
#define ITEMS 3000
#define OWNER_PAGES 12

// Pages belong to one budget, which is charged for all of each, and are given back
// as soon as they are empty.
static void test_objects(struct memory_budget* root) {
  static struct budget_cache caches[2];

  static struct {
    unsigned char* data;
    int owner, cache;
    unsigned char fill;
  } items[ITEMS];

  static const size_t sizes[2] = {40, 1300};
  struct memory_budget* owners[OWNERS];
  size_t count = 0;
  size_t start = root->used;
  size_t free = pmm_free_count();
  assert(budget_cache_init(&caches[0], sizes[0]) == 0);
  assert(budget_cache_init(&caches[1], sizes[1]) == 0);
  for (int i = 0; i < OWNERS; ++i) {
    owners[i] = memory_budget_create(root, 0, OWNER_PAGES * PAGE);
    assert(owners[i] != NULL);
  }
  size_t refused = 0;
  for (int step = 0; step < 200000; ++step) {
    // Alternate between mostly allocating and mostly freeing.
    bool grow = next_random() % 8 < (step / 5000 % 2 ? 2 : 6);
    if (grow && count < ITEMS) {
      int owner = (int)(next_random() % OWNERS);
      int cache = next_random() % 8 == 0;
      size_t used = memory_budget_get(owners[owner]).used;
      unsigned char* data = budget_zalloc(owners[owner], &caches[cache]);
      if (data == NULL) {
        assert(used == OWNER_PAGES * PAGE);
        ++refused;
        continue;
      }
      for (size_t i = 0; i < sizes[cache]; ++i) {
        assert(data[i] == 0);
      }
      unsigned char fill = (unsigned char)(next_random() | 1);
      memset(data, fill, sizes[cache]);
      items[count].data = data;
      items[count].owner = owner;
      items[count].cache = cache;
      items[count++].fill = fill;
    } else if (!grow && count != 0) {
      size_t pick = next_random() % count;
      int owner = items[pick].owner;
      struct budget_cache* cache = &caches[items[pick].cache];
      unsigned char* data = items[pick].data;
      for (size_t i = 0; i < sizes[items[pick].cache]; ++i) {
        assert(data[i] == items[pick].fill);
      }
      // None of these is where it came from.
      assert(budget_free(owners[(owner + 1) % OWNERS], cache, data) != 0);
      assert(budget_free(owners[owner], &caches[!items[pick].cache], data) !=
             0);
      assert(budget_free(NULL, cache, data) != 0);
      assert(budget_free(owners[owner], cache, data + 8) != 0);
      assert(budget_free(owners[owner], cache, data) == 0);
      items[pick] = items[--count];
    }
    size_t taken = (free - pmm_free_count()) * PAGE;
    assert(root->used - start == taken);
    if (step % 1000 == 0) {
      // Count the pages of every owner, none of which may be shared.
      size_t pages[OWNERS] = {0};
      for (size_t i = 0; i < count; ++i) {
        uintptr_t page = (uintptr_t)items[i].data / PAGE;
        bool first = true;
        for (size_t j = 0; j < i; ++j) {
          if ((uintptr_t)items[j].data / PAGE == page) {
            assert(items[j].owner == items[i].owner);
            first = false;
          }
        }
        pages[items[i].owner] += first;
      }
      for (int i = 0; i < OWNERS; ++i) {
        assert(memory_budget_get(owners[i]).used == pages[i] * PAGE);
      }
    }
  }
  assert(refused > 100);
  // An object keeps a budget which is closed.
  for (int i = 0; i < OWNERS; ++i) {
    memory_budget_close(owners[i]);
  }
  while (count != 0) {
    --count;
    assert(budget_free(owners[items[count].owner], &caches[items[count].cache],
                       items[count].data) == 0);
  }
  assert(pmm_free_count() == free && root->used == start);

  // Not charged to anyone.
  void* item = budget_zalloc(NULL, &caches[0]);
  assert(item != NULL && pmm_free_count() == free - 1);
  assert(root->used == start);
  assert(budget_free(NULL, &caches[0], item) == 0);
  assert(pmm_free_count() == free);

  // Running out of pages leaves nothing charged.
  uintptr_t pages = 0;
  uintptr_t page;
  while (budget_pmm_alloc(root, 1, &page) == PMM_OK) {
    *(uintptr_t*)page = pages;
    pages = page;
  }
  // This takes the spare page, if there is one.
  item = root->spare != 0 ? budget_zalloc(root, &caches[1]) : NULL;
  assert(root->spare == 0);
  size_t full = root->used;
  assert(budget_zalloc(root, &caches[0]) == NULL);
  assert(memory_budget_create(root, 0, 1) == NULL);
  assert(root->used == full);
  if (item != NULL) {
    assert(budget_free(root, &caches[1], item) == 0);
  }
  while (pages != 0) {
    page = pages;
    pages = *(uintptr_t*)page;
    budget_pmm_free(root, page, 1);
  }
  assert(pmm_free_count() == free && root->used == start);
}

// The allocator for what the kernel needs itself.
static void test_kmem_cache(void) {
  static struct kmem_cache cache;
  static void* items[500];
  size_t free = pmm_free_count();
  assert(kmem_cache_init(&cache, "test", 4097) != 0);
  assert(kmem_cache_init(&cache, "test", 200) == 0);
  for (int round = 0; round < 20; ++round) {
    for (size_t i = 0; i < 500; ++i) {
      items[i] = kmem_cache_zalloc(&cache);
      assert(items[i] != NULL);
      memset(items[i], round + 1, 200);
    }
    for (size_t i = 0; i < 500; ++i) {
      assert(((unsigned char*)items[i])[199] == round + 1);
    }
    assert(kmem_cache_destroy(&cache) != 0);
    for (size_t count = 500; count != 0;) {
      size_t pick = next_random() % count;
      assert(kmem_cache_free(&cache, items[pick]) == 0);
      items[pick] = items[--count];
    }
    // It keeps one page.
    assert(pmm_free_count() == free - 1);
  }
  assert(kmem_cache_destroy(&cache) == 0 && pmm_free_count() == free);
}

// Make sure that a page is only kept while that helps.
static void test_spare(struct memory_budget* root) {
  static struct budget_cache cache;
  assert(budget_cache_init(&cache, 2000) == 0);
  size_t start = memory_budget_get(root).used;
  struct memory_budget* budget = memory_budget_create(root, 0, 2 * PAGE);
  size_t created = memory_budget_get(root).used;
  size_t free = pmm_free_count();
  void* first = budget_zalloc(budget, &cache);
  assert(budget_free(budget, &cache, first) == 0);
  assert(pmm_free_count() == free - 1);
  assert(memory_budget_get(budget).used == 0);
  assert(memory_budget_get(root).used == created + PAGE);
  // It is used again, cleared.
  for (int i = 0; i < 10; ++i) {
    unsigned char* item = budget_zalloc(budget, &cache);
    assert(item == first && item[0] == 0 && item[1999] == 0);
    memset(item, 1, 2000);
    assert(pmm_free_count() == free - 1);
    assert(memory_budget_get(budget).used == PAGE);
    assert(budget_free(budget, &cache, item) == 0);
  }
  // All of the limit is still there for other things.
  assert(memory_budget_charge(budget, 2 * PAGE));
  assert(pmm_free_count() == free);
  memory_budget_uncharge(budget, 2 * PAGE);
  // So is that of a budget above.
  struct memory_budget* low = memory_budget_create(budget, 0, SIZE_MAX);
  assert(low != NULL);
  assert(budget_free(budget, &cache, budget_zalloc(budget, &cache)) == 0);
  assert(budget->spare != 0 && !memory_budget_charge(low, PAGE + 1));
  assert(budget_free(budget, &cache, budget_zalloc(budget, &cache)) == 0);
  assert(budget->spare != 0 && memory_budget_charge(low, PAGE));
  assert(budget->spare == 0);
  memory_budget_uncharge(low, PAGE);
  memory_budget_close(low);
  // Closing gives it up, and nothing is kept afterwards.
  first = budget_zalloc(budget, &cache);
  void* others[2] = {budget_zalloc(budget, &cache),
                     budget_zalloc(budget, &cache)};
  assert(first != NULL && others[0] != NULL && others[1] != NULL);
  assert(budget_free(budget, &cache, others[1]) == 0);
  assert(pmm_free_count() == free - 2);
  memory_budget_close(budget);
  assert(pmm_free_count() == free - 1);
  assert(budget_free(budget, &cache, first) == 0);
  assert(budget_free(budget, &cache, others[0]) == 0);
  assert(memory_budget_get(root).used == start);
}

int main(void) {
  assert(pmm_init() == PMM_OK);
  assert(init_memory_budgets() == 0);
  struct memory_budget* root = memory_budget_root();
  test_kmem_cache();
  test_spare(root);
  test_objects(root);
  test_refusal(root);
  // Leave little enough for the limit above to matter.
  memory_budget_limit_root();
  size_t limit = memory_budget_get(root).limit;
  size_t taken = limit - 200000;
  assert(limit - root->used <= pmm_free_count() * PAGE &&
         memory_budget_charge(root, taken));
  test_random(root, 200000);
  memory_budget_uncharge(root, taken);
  puts("Budget tests passed.");
  return 0;
}
