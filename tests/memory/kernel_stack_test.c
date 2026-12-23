/* Checks that kernel stacks work with scattered memory, reuse their addresses, and
 leave nothing behind when memory runs out. Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Itests/dma/include -Itests/dma \
 -Ikernel/include -Icommon/include tests/memory/kernel_stack_test.c \
 kernel/memory/kernel_stack.c kernel/memory/budget.c kernel/memory/kmem_cache.c \
 kernel/memory/kmem_slab.c kernel/memory/pmm.c common/memory.c \
 -o /tmp/kernel_stack_test && /tmp/kernel_stack_test
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <arch/memory/layout.h>
#include <core/panic.h>
#include <memory/budget.h>
#include <memory/kernel_stack.h>
#include <memory/vmm.h>
#include "host_stubs.h"

#define PAGE 4096
#define STACK_PAGES (KERNEL_STACK_SIZE / PAGE)
#define MAX_STACKS 20
#define WINDOW_PAGES (MAX_STACKS * 2 * STACK_PAGES)

// Which page is mapped at each address of the first few stacks.
static uintptr_t mapped[WINDOW_PAGES];
static bool fail_mapping;

void kpanic(const char* format, ...) {
  puts(format);
  abort();
}

static uintptr_t* find(virt_addr_t virt, size_t count) {
  size_t first = (virt - KERNEL_STACKS_BASE) / PAGE;
  assert(virt >= KERNEL_STACKS_BASE && virt % PAGE == 0);
  // This also checks that no more addresses are used than necessary.
  assert(first + count <= WINDOW_PAGES);
  return &mapped[first];
}

enum vmm_status vmm_map_pages(struct vmm_space* space, virt_addr_t virt,
                              const phys_addr_t* pages, size_t count,
                              uint8_t flags) {
  assert(space == &kernel_space && flags == (PAGE_READ | PAGE_WRITE));
  if (fail_mapping) {
    return VMM_ERROR;
  }
  uintptr_t* entries = find(virt, count);
  for (size_t i = 0; i < count; ++i) {
    assert(entries[i] == 0 && pages[i] != 0);
    entries[i] = pages[i];
  }
  return VMM_OK;
}

enum vmm_status vmm_unmap(struct vmm_space* space, virt_addr_t virt,
                          size_t size) {
  assert(space == &kernel_space);
  uintptr_t* entries = find(virt, size / PAGE);
  for (size_t i = 0; i < size / PAGE; ++i) {
    assert(entries[i] != 0);
    entries[i] = 0;
  }
  return VMM_OK;
}

static void check_stack(const struct kernel_stack* stack, unsigned char fill) {
  uintptr_t top = kernel_stack_top(stack);
  uintptr_t* entries = find(top - 2 * KERNEL_STACK_SIZE, 2 * STACK_PAGES);
  for (size_t i = 0; i < STACK_PAGES; ++i) {
    // The area below is never mapped.
    assert(entries[i] == 0 && entries[STACK_PAGES + i] != 0);
    unsigned char* page = (unsigned char*)entries[STACK_PAGES + i];
    for (size_t j = 0; j < PAGE; ++j) {
      assert(page[j] == fill);
    }
  }
}

static void fill_stack(const struct kernel_stack* stack, unsigned char fill) {
  uintptr_t* entries =
      find(kernel_stack_top(stack) - KERNEL_STACK_SIZE, STACK_PAGES);
  for (size_t i = 0; i < STACK_PAGES; ++i) {
    memset((void*)entries[i], fill, PAGE);
  }
}

int main(void) {
  assert(pmm_init() == PMM_OK && init_memory_budgets() == 0);
  assert(init_kernel_stacks() == 0);
  struct memory_budget* root = memory_budget_root();
  struct memory_budget* budget =
      memory_budget_create(root, 0, MAX_STACKS * KERNEL_STACK_SIZE);
  assert(budget != NULL);
  // The records of the stacks keep a page.
  kernel_stack_destroy(kernel_stack_create(NULL), NULL);
  size_t free = pmm_free_count();

  // Take all memory, and give back every other page.
  static uintptr_t taken[4096];
  size_t taken_count = 0;
  while (pmm_alloc(1, &taken[taken_count]) == PMM_OK) {
    ++taken_count;
  }
  size_t returned = 0;
  for (size_t i = 0; i < taken_count; ++i) {
    if (taken[i] / PAGE % 2 == 0) {
      assert(pmm_free(taken[i], 1) == PMM_OK);
      taken[i] = 0;
      ++returned;
    }
  }
  uintptr_t phys;
  assert(pmm_alloc(2, &phys) != PMM_OK);

  struct kernel_stack* stacks[MAX_STACKS];
  size_t possible = returned / STACK_PAGES;
  if (possible > MAX_STACKS) {
    possible = MAX_STACKS;
  }
  assert(possible > 2);
  for (int round = 0; round < 50; ++round) {
    for (size_t i = 0; i < possible; ++i) {
      stacks[i] = kernel_stack_create(budget);
      assert(stacks[i] != NULL);
      check_stack(stacks[i], 0);
      fill_stack(stacks[i], (unsigned char)(i + 1));
    }
    assert(memory_budget_get(budget).used == possible * KERNEL_STACK_SIZE);
    // Whether the limit or the memory is reached, nothing is left behind.
    size_t left = pmm_free_count();
    for (int i = 0; i < 100; ++i) {
      assert(kernel_stack_create(budget) == NULL);
    }
    assert(pmm_free_count() == left);
    assert(memory_budget_get(budget).used == possible * KERNEL_STACK_SIZE);
    for (size_t i = 0; i < possible; ++i) {
      size_t index = (i * 7 + (size_t)round) % possible;
      if (possible % 7 == 0) {
        index = i;
      }
      check_stack(stacks[index], (unsigned char)(index + 1));
      kernel_stack_destroy(stacks[index], budget);
    }
    assert(memory_budget_get(budget).used == 0);
    assert(pmm_free_count() == returned);
  }

  fail_mapping = true;
  for (int i = 0; i < 100; ++i) {
    assert(kernel_stack_create(budget) == NULL);
  }
  fail_mapping = false;
  assert(pmm_free_count() == returned);
  assert(memory_budget_get(budget).used == 0);

  for (size_t i = 0; i < taken_count; ++i) {
    if (taken[i] != 0) {
      assert(pmm_free(taken[i], 1) == PMM_OK);
    }
  }
  assert(pmm_free_count() == free);
  puts("Kernel stack tests passed.");
  return 0;
}
