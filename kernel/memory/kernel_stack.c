#include <memory/kernel_stack.h>

#include <stdbool.h>
#include <stddef.h>
#include <arch/memory/layout.h>
#include <common/memory.h>
#include <core/panic.h>
#include <memory/budget.h>
#include <memory/kmem_cache.h>
#include <memory/pmm.h>
#include <memory/vmm.h>
#include <sync/spinlock.h>

#define STACK_PAGES (KERNEL_STACK_SIZE / PMM_FRAME_SIZE)
// The lower half of each slot is never mapped.
#define SLOT_SIZE (2 * KERNEL_STACK_SIZE)

// Describes a slot, and is kept to be used again once the stack in it is gone. So
// there are only as many slots, and page tables for them, as were in use at once.
struct kernel_stack {
  uintptr_t base;
  uintptr_t pages[STACK_PAGES];
  struct kernel_stack* next_free;
};

static struct kmem_cache slot_cache;
// Protects those below. Not held while mapping.
static struct spinlock slots_lock = SPINLOCK_INIT;
static struct kernel_stack* free_slots;
static size_t slot_count;

int init_kernel_stacks(void) {
  return kmem_cache_init(&slot_cache, "kernel_stack",
                         sizeof(struct kernel_stack));
}

static struct kernel_stack* take_slot(void) {
  bool irq = spin_lock_irqsave(&slots_lock);
  struct kernel_stack* stack = free_slots;
  if (stack != NULL) {
    free_slots = stack->next_free;
  } else if (slot_count < KERNEL_STACKS_SIZE / SLOT_SIZE) {
    stack = kmem_cache_zalloc(&slot_cache);
    if (stack != NULL) {
      stack->base =
          KERNEL_STACKS_BASE + slot_count++ * SLOT_SIZE + KERNEL_STACK_SIZE;
    }
  }
  spin_unlock_irqrestore(&slots_lock, irq);
  return stack;
}

static void put_slot(struct kernel_stack* stack) {
  bool irq = spin_lock_irqsave(&slots_lock);
  stack->next_free = free_slots;
  free_slots = stack;
  spin_unlock_irqrestore(&slots_lock, irq);
}

// Free the pages of a stack which is not mapped.
static void discard(struct kernel_stack* stack, struct memory_budget* budget,
                    size_t page_count) {
  for (size_t i = 0; i < page_count; ++i) {
    budget_pmm_free(budget, stack->pages[i], 1);
  }
  put_slot(stack);
}

struct kernel_stack* kernel_stack_create(struct memory_budget* budget) {
  struct kernel_stack* stack = take_slot();
  if (stack == NULL) {
    return NULL;
  }
  for (size_t i = 0; i < STACK_PAGES; ++i) {
    if (budget_pmm_alloc(budget, 1, &stack->pages[i]) != PMM_OK) {
      discard(stack, budget, i);
      return NULL;
    }
    memory_set((void*)arch_phys_to_virt(stack->pages[i]), 0, PMM_FRAME_SIZE);
  }
  if (vmm_map_pages(vmm_get_kernel_space(), stack->base, stack->pages,
                    STACK_PAGES, PAGE_READ | PAGE_WRITE) != VMM_OK) {
    discard(stack, budget, STACK_PAGES);
    return NULL;
  }
  return stack;
}

void kernel_stack_destroy(struct kernel_stack* stack,
                          struct memory_budget* budget) {
  if (vmm_unmap(vmm_get_kernel_space(), stack->base, KERNEL_STACK_SIZE) !=
      VMM_OK) {
    kpanic("Failed to unmap a kernel stack.\n");
  }
  discard(stack, budget, STACK_PAGES);
}

uintptr_t kernel_stack_top(const struct kernel_stack* stack) {
  return stack->base + KERNEL_STACK_SIZE;
}
