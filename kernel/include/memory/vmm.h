#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <arch/memory/paging.h>

enum vmm_status {
  VMM_OK = 0,
  VMM_ERROR = -1,
};

struct memory_budget;

struct vmm_space {
  phys_addr_t root_phys;
  size_t tag;
  struct memory_budget* budget;  // Pays for page tables. NULL for the kernel.
};

enum vmm_status vmm_init(void);

struct vmm_space* vmm_get_kernel_space(void);

// Create a new address space (allocates root page table and copies shared kernel mappings).
// The caller must have set its budget.
enum vmm_status vmm_create_space(struct vmm_space* space);

// Caller must first switch every hart away and stop all users of this space.
// Destroy a user address space and free its non-kernel page tables and tag.
enum vmm_status vmm_destroy_space(struct vmm_space* space);

// Switch the active hardware MMU address space
void vmm_switch_space(const struct vmm_space* space);

enum vmm_status vmm_map(struct vmm_space* space, virt_addr_t virt,
                        phys_addr_t phys, size_t size, uint8_t flags);

// Map separate pages next to each other. Maps nothing on failure.
enum vmm_status vmm_map_pages(struct vmm_space* space, virt_addr_t virt,
                              const phys_addr_t* pages, size_t count,
                              uint8_t flags);

// Map device registers into the kernel at their direct-map address, returning
// NULL on failure. The range must not contain RAM. Mapping a range again returns
// the existing mapping. Relies on the platform making the physical range
// uncacheable.
void* vmm_map_device(phys_addr_t phys, size_t size);

// Whether vmm_map_device was called for any of these pages.
bool vmm_is_kernel_device(phys_addr_t phys, size_t size);

enum vmm_status vmm_unmap(struct vmm_space* space, virt_addr_t virt,
                          size_t size);

enum vmm_status vmm_unmap_page(struct vmm_space* space, virt_addr_t virt,
                               struct page_status* out_status);

enum vmm_status vmm_translate(const struct vmm_space* space, virt_addr_t virt,
                              phys_addr_t* phys);
