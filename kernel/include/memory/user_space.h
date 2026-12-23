#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/rbtree.h>
#include <memory/frame.h>
#include <memory/vmm.h>
#include <sync/spinlock.h>

// The user part of a process's address space. Records what is mapped where, so
// that memory stays allocated for as long as it can be reached.
struct user_space {
  struct vmm_space vmm;
  // Held while user memory is accessed through its physical address, which keeps
  // it from being unmapped and freed. Taken before the paging lock.
  struct spinlock lock;
  bool closed;              // Destroyed, so nothing can be mapped.
  struct rb_tree mappings;  // By address.
};

int init_user_spaces(void);

// Page tables and records of mappings are charged to the budget, but not the memory
// which is mapped.
enum vmm_status user_space_create(struct user_space* space,
                                  struct memory_budget* budget);
// Remove every mapping and refuse new ones. No CPU may still have the space
// loaded, but other processes may still try to map memory in it.
void user_space_destroy(struct user_space* space);

// These return a syscall error code. Addresses and sizes must be page-aligned
// and in the user half. The address to map at can also be VADDR_ANY to pick a free
// one. The address used is stored in mapped unless that is NULL.

// Map part of a frame object, taking a reference for as long as it is mapped.
int user_space_map_frame(struct user_space* space, virt_addr_t virt,
                         struct frame_view view, uint8_t flags,
                         virt_addr_t* mapped);
// Map memory which is never freed, such as device registers.
int user_space_map_range(struct user_space* space, virt_addr_t virt,
                         phys_addr_t phys, size_t size, uint8_t flags,
                         virt_addr_t* mapped);
// Unmap one or more adjacent mappings. Fails without changing anything if the
// range has gaps or covers only part of a mapping.
int user_space_unmap(struct user_space* space, virt_addr_t virt, size_t size);
