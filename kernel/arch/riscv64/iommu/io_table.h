#pragma once

#include <stddef.h>
#include <stdint.h>
#include <iommu/iommu.h>

// Sv39 page tables walked by the IOMMU. They are kept apart from the CPU's
// tables, which share kernel mappings, may defer A/D updates to hardware and
// free table frames without telling the IOMMU.

// Highest address in the positive half of the Sv39 space.
#define IO_TABLE_LAST ((1ULL << 38) - 1)

// Tables are charged to the budget, which must be the same for every call on a root.

// Allocate an empty root. Table frames must lie at or below phys_last.
enum iommu_result io_table_create(struct memory_budget* budget,
                                  phys_addr_t phys_last, phys_addr_t* out_root);
// The IOMMU must no longer be able to walk the table.
void io_table_destroy(struct memory_budget* budget, phys_addr_t root);

// The caller serialises changes and issues invalidations. Failure may leave an
// earlier part of the range mapped.
enum iommu_result io_table_map(struct memory_budget* budget, phys_addr_t root,
                               phys_addr_t phys_last, uint64_t iova,
                               phys_addr_t phys, size_t size,
                               unsigned permissions);
// Clears leaves only; intermediate tables live until io_table_destroy(), so
// leaf invalidations are sufficient afterwards.
void io_table_unmap(phys_addr_t root, uint64_t iova, size_t size);
