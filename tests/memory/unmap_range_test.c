/* Host test of range unmapping against a simple model, checking what other CPUs
 could still have cached. Run from the repository root:
 cc -std=gnu11 -O2 -Wall -Wextra -Werror -Itests/dma/include \
 -Ikernel/include -Icommon/include \
 -Ikernel/arch/riscv64/include tests/memory/unmap_range_test.c \
 kernel/arch/riscv64/memory/paging/paging.c \
 kernel/memory/budget.c kernel/memory/kmem_cache.c kernel/memory/kmem_slab.c common/memory.c \
 -o /tmp/unmap_range_test && /tmp/unmap_range_test
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arch/cpu.h>
#include <arch/memory/paging.h>
#include <memory/pmm.h>

#define FRAMES 1024
#define MIB (1ULL << 20)
#define GIB (1ULL << 30)
// The model covers a window around a boundary between Level 1 tables.
#define WINDOW_PAGES 4096
#define WINDOW (GIB - 8 * MIB)
#define VALID 1
#define LEAF 0xe

static _Alignas(4096) uint64_t ram[FRAMES][512];
// The tables as of the last flush: what another CPU may still be using.
static uint64_t flushed[FRAMES][512];
static bool used[FRAMES];
static size_t used_count, flush_count;
static uintptr_t root;
static bool model[WINDOW_PAGES];

static size_t frame_index(uintptr_t phys) {
  return (phys - (uintptr_t)ram) / 4096;
}

static uintptr_t table_address(uint64_t pte) {
  return (pte >> 10) << 12;
}

static bool reachable(size_t frame) {
  if (frame == frame_index(root)) {
    return true;
  }
  const uint64_t* top = flushed[frame_index(root)];
  for (size_t i = 0; i < 512; ++i) {
    if (!(top[i] & VALID) || (top[i] & LEAF)) {
      continue;
    }
    size_t middle = frame_index(table_address(top[i]));
    if (middle == frame) {
      return true;
    }
    for (size_t j = 0; j < 512; ++j) {
      uint64_t pte = flushed[middle][j];
      if ((pte & VALID) && !(pte & LEAF) &&
          frame_index(table_address(pte)) == frame) {
        return true;
      }
    }
  }
  return false;
}

static bool mapped_when_flushed(uintptr_t va) {
  const uint64_t* table = flushed[frame_index(root)];
  for (int level = 2;; --level) {
    uint64_t pte = table[(va >> (12 + 9 * level)) & 511];
    if (!(pte & VALID)) {
      return false;
    }
    if (pte & LEAF) {
      return true;
    }
    table = flushed[frame_index(table_address(pte))];
  }
}

enum pmm_result pmm_alloc(size_t frames, uintptr_t* out) {
  assert(frames == 1);
  for (size_t i = 0; i < FRAMES; ++i) {
    if (!used[i]) {
      used[i] = true;
      ++used_count;
      *out = (uintptr_t)ram[i];
      return PMM_OK;
    }
  }
  return PMM_ERROR_NO_FREE_FRAME;
}

enum pmm_result pmm_free(uintptr_t base, size_t frames) {
  size_t index = frame_index(base);
  assert(frames == 1 && used[index] && !reachable(index));
  used[index] = false;
  --used_count;
  memset(ram[index], 0xff, 4096);
  return PMM_OK;
}

size_t riscv64_paging_probe_asids(void) {
  return 0;
}

void arch_paging_flush_all(void) {
  ++flush_count;
  memcpy(flushed, ram, sizeof(ram));
}

void arch_paging_flush_page(uintptr_t virt) {
  (void)virt;
  arch_paging_flush_all();
}

void arch_paging_flush_tag(size_t tag) {
  (void)tag;
  arch_paging_flush_all();
}

void riscv64_paging_activate(phys_addr_t phys, size_t id) {
  (void)phys;
  (void)id;
}

bool arch_interrupts_enabled(void) {
  return false;
}

void arch_interrupts_disable(void) {}

void arch_interrupts_enable(void) {}

bool arch_cpu_has_feature(enum cpu_feature feature) {
  (void)feature;
  return false;
}

uintptr_t arch_phys_to_virt(uintptr_t phys) {
  return phys;
}

// For the parts of the allocators which this does not use.
size_t pmm_free_count(void) {
  abort();
}

uintptr_t arch_virt_to_phys(uintptr_t virt) {
  (void)virt;
  abort();
}

void kpanic(const char* format, ...) {
  puts(format);
  abort();
}

static void check_model(void) {
  for (size_t i = 0; i < WINDOW_PAGES; ++i) {
    uintptr_t va = WINDOW + i * 4096;
    uintptr_t phys;
    int result = arch_paging_query(root, va, &phys, NULL);
    assert(result == (model[i] ? PAGING_OK : PAGING_ERR_NOT_MAPPED));
    assert(!model[i] || phys == va);
    assert(mapped_when_flushed(va) == model[i]);
  }
}

static void random_test(void) {
  srand(1);
  for (int round = 0; round < 4000; ++round) {
    size_t first = (size_t)rand() % WINDOW_PAGES;
    size_t count = 1 + (size_t)rand() % (WINDOW_PAGES - first);
    // Often use boundaries of large leaves.
    if (rand() % 2) {
      first &= ~(size_t)511;
      count = (count + 511) & ~(size_t)511;
    }
    bool map = rand() % 2;
    int expected = PAGING_OK;
    for (size_t i = first; i < first + count; ++i) {
      if (model[i] == map) {
        expected = map ? PAGING_ERR_ALREADY_MAPPED : PAGING_ERR_NOT_MAPPED;
        break;
      }
      model[i] = map;
    }
    size_t flushes = flush_count;
    // Identity mapping lets aligned ranges use large leaves.
    int result = map ? arch_paging_map_range(root, WINDOW + first * 4096,
                                             WINDOW + first * 4096,
                                             count * 4096, PAGE_READ, NULL)
                     : arch_paging_unmap_range(root, WINDOW + first * 4096,
                                               count * 4096, NULL);
    assert(result == expected);
    // One for the range, and one for splitting a large leaf at each end.
    assert(flush_count - flushes <= 3);
    check_model();
  }
}

int main(void) {
  // The first space is the kernel's; keep a user one.
  uintptr_t kernel;
  assert(arch_paging_create_space(NULL, &kernel) == PAGING_OK);
  root = kernel;
  assert(arch_paging_create_space(NULL, &root) == PAGING_OK);
  arch_paging_flush_all();
  size_t empty = used_count;

  // Large leaves inside the range are cleared whole, and unaligned ends split.
  assert(arch_paging_map_range(root, 4 * GIB, 4 * GIB, 2 * GIB, PAGE_READ,
                               NULL) == PAGING_OK);
  size_t flushes = flush_count;
  assert(arch_paging_unmap_range(root, 4 * GIB, GIB, NULL) == PAGING_OK);
  assert(flush_count == flushes + 1 && used_count == empty);
  assert(arch_paging_unmap_range(root, 5 * GIB, GIB - 4096, NULL) == PAGING_OK);
  uintptr_t phys;
  assert(arch_paging_query(root, 6 * GIB - 4096, &phys, NULL) == PAGING_OK);
  assert(phys == 6 * GIB - 4096);
  assert(arch_paging_unmap_range(root, 6 * GIB - 4096, 4096, NULL) ==
         PAGING_OK);
  assert(used_count == empty);

  // Many small pages need one flush, and no table is left behind.
  assert(arch_paging_map_range(root, 4 * GIB, 4096, 256 * MIB, PAGE_READ,
                               NULL) == PAGING_OK);
  flushes = flush_count;
  assert(arch_paging_unmap_range(root, 4 * GIB, 256 * MIB, NULL) == PAGING_OK);
  assert(flush_count == flushes + 1 && used_count == empty);

  // Nothing is flushed if nothing was unmapped.
  assert(arch_paging_unmap_range(root, 4 * GIB, 4096, NULL) ==
         PAGING_ERR_NOT_MAPPED);
  assert(flush_count == flushes + 1);

  // Separate pages take one flush, and stay unmapped if one of them cannot be.
  const uintptr_t pages[4] = {9 * GIB, 7 * GIB, 8 * GIB + 4096, 4096};
  const uintptr_t at = 4 * GIB + 2 * MIB - 8192;
  flushes = flush_count;
  assert(arch_paging_map_pages(root, at, pages, 4, PAGE_READ, NULL) ==
         PAGING_OK);
  assert(flush_count == flushes + 1);
  for (size_t i = 0; i < 4; ++i) {
    assert(arch_paging_query(root, at + i * 4096, &phys, NULL) == PAGING_OK);
    assert(phys == pages[i]);
  }
  assert(arch_paging_map_pages(root, at - 8192, pages, 4, PAGE_READ, NULL) ==
         PAGING_ERR_ALREADY_MAPPED);
  assert(arch_paging_query(root, at - 8192, &phys, NULL) ==
         PAGING_ERR_NOT_MAPPED);
  assert(arch_paging_query(root, at - 4096, &phys, NULL) ==
         PAGING_ERR_NOT_MAPPED);
  assert(arch_paging_unmap_range(root, at, 4 * 4096, NULL) == PAGING_OK);
  assert(used_count == empty);

  random_test();
  for (size_t i = 0; i < WINDOW_PAGES; ++i) {
    if (model[i]) {
      assert(arch_paging_unmap(root, WINDOW + i * 4096) == PAGING_OK);
      model[i] = false;
    }
  }
  check_model();
  assert(used_count == empty);
  puts("Range unmapping tests passed.");
}
