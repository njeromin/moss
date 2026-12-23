#include "io_table.h"

#include <arch/memory/layout.h>
#include <asm/pte.h>
#include <common/memory.h>
#include <memory/budget.h>
#include <memory/pmm.h>

#define TABLE_ENTRIES 512

static uint64_t* table_at(phys_addr_t phys) {
  return (uint64_t*)arch_phys_to_virt(phys);
}

static size_t table_index(uint64_t iova, int level) {
  return (iova >> (PAGE_SHIFT + level * 9)) & (TABLE_ENTRIES - 1);
}

enum iommu_result io_table_create(struct memory_budget* budget,
                                  phys_addr_t phys_last,
                                  phys_addr_t* out_root) {
  phys_addr_t phys;
  if (budget_pmm_alloc(budget, 1, &phys) != PMM_OK) {
    return IOMMU_ERROR_NO_MEMORY;
  }
  if (phys > phys_last) {
    budget_pmm_free(budget, phys, 1);
    return IOMMU_ERROR_NO_MEMORY;
  }
  memory_set(table_at(phys), 0, PAGE_SIZE);
  *out_root = phys;
  return IOMMU_OK;
}

static void destroy_level(struct memory_budget* budget, phys_addr_t phys,
                          int level) {
  if (level > 0) {
    const uint64_t* table = table_at(phys);
    for (size_t i = 0; i < TABLE_ENTRIES; ++i) {
      if (table[i] & PTE_VALID) {
        destroy_level(budget, pte_to_phys(table[i]), level - 1);
      }
    }
  }
  budget_pmm_free(budget, phys, 1);
}

void io_table_destroy(struct memory_budget* budget, phys_addr_t root) {
  destroy_level(budget, root, 2);
}

enum iommu_result io_table_map(struct memory_budget* budget, phys_addr_t root,
                               phys_addr_t phys_last, uint64_t iova,
                               phys_addr_t phys, size_t size,
                               unsigned permissions) {
  // Without a process_id, devices access memory with user privilege. Hardware
  // A/D updates are not enabled, so set both bits in advance. Write-only leaves
  // are a reserved encoding, so writable pages are always readable.
  uint64_t flags = PTE_VALID | PTE_USER | PTE_READ | PTE_ACCESSED;
  if (permissions & IOMMU_WRITE) {
    flags |= PTE_WRITE | PTE_DIRTY;
  }

  for (size_t done = 0; done < size; done += PAGE_SIZE) {
    uint64_t* table = table_at(root);
    for (int level = 2; level > 0; --level) {
      uint64_t* pte = &table[table_index(iova + done, level)];
      if (!(*pte & PTE_VALID)) {
        phys_addr_t child;
        enum iommu_result result = io_table_create(budget, phys_last, &child);
        if (result != IOMMU_OK) {
          return result;
        }
        // Publish the table only once it is seen to be empty.
        __atomic_store_n(pte, phys_to_ppn(child) | PTE_VALID, __ATOMIC_RELEASE);
      }
      table = table_at(pte_to_phys(*pte));
    }
    uint64_t* pte = &table[table_index(iova + done, 0)];
    if (*pte & PTE_VALID) {
      return IOMMU_ERROR_INVALID_INPUT;
    }
    __atomic_store_n(pte, phys_to_ppn(phys + done) | flags, __ATOMIC_RELEASE);
  }
  return IOMMU_OK;
}

void io_table_unmap(phys_addr_t root, uint64_t iova, size_t size) {
  for (size_t done = 0; done < size; done += PAGE_SIZE) {
    uint64_t* table = table_at(root);
    int level = 2;
    for (; level > 0; --level) {
      uint64_t pte = table[table_index(iova + done, level)];
      if (!(pte & PTE_VALID)) {
        break;
      }
      table = table_at(pte_to_phys(pte));
    }
    if (level == 0) {
      __atomic_store_n(&table[table_index(iova + done, 0)], 0,
                       __ATOMIC_RELAXED);
    }
  }
}
