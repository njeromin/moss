#pragma once

#include <stdint.h>
#include <asm/paging_info.h>

// Page-table entry format shared by the CPU's and the IOMMU's Sv39 tables.
#define PTE_PPN_SHIFT 10

#define PTE_VALID (1ULL << 0)
#define PTE_READ (1ULL << 1)
#define PTE_WRITE (1ULL << 2)
#define PTE_EXECUTE (1ULL << 3)
#define PTE_USER (1ULL << 4)
#define PTE_GLOBAL (1ULL << 5)
#define PTE_ACCESSED (1ULL << 6)
#define PTE_DIRTY (1ULL << 7)

// Convert PTE to its target physical address
static inline uintptr_t pte_to_phys(uint64_t pte) {
  return ((pte >> PTE_PPN_SHIFT) << PAGE_SHIFT);
}

// Convert physical address to PTE PPN bits
static inline uint64_t phys_to_ppn(uintptr_t pa) {
  return ((pa >> PAGE_SHIFT) << PTE_PPN_SHIFT);
}
