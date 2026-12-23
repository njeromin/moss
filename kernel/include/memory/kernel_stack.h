#pragma once

#include <stdint.h>

// Stacks for running kernel code. Each is mapped from separate pages, so it does not
// need contiguous memory, above an unmapped area which catches overflows. As they
// are outside the direct map, arch_virt_to_phys() does not work for anything on them.

struct memory_budget;
struct kernel_stack;

int init_kernel_stacks(void);

// The budget pays for the stack, but not for its page tables, of which there are few.
// NULL if there is not enough memory. The stack is cleared.
struct kernel_stack* kernel_stack_create(struct memory_budget* budget);
// No CPU may be using the stack. Takes the budget which it was created with.
void kernel_stack_destroy(struct kernel_stack* stack,
                          struct memory_budget* budget);
uintptr_t kernel_stack_top(const struct kernel_stack* stack);
