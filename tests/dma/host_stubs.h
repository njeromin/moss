#pragma once

// Host replacements for the kernel services used by the DMA code. Included once
// by each standalone test.

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <memory/boot_alloc.h>
#include <memory/memory_map.h>
#include <memory/pmm.h>
#include <memory/vmm.h>

static _Alignas(8192) unsigned char ram[4096 * 64];
static _Alignas(4096) unsigned char metadata[4096];
static size_t metadata_used;
static struct memory_region available = {.offset = (uintptr_t)ram,
                                         .size = sizeof(ram)};
static struct memory_map memory_map = {.available = &available,
                                       .available_count = 1,
                                       .available_capacity = 1};
static struct vmm_space kernel_space = {.root_phys = 1};
static uintptr_t gap_page;
static bool interrupts_enabled = true;

const struct memory_map* memory_map_get(void) {
  return &memory_map;
}

void* boot_alloc(size_t size, size_t alignment) {
  size_t start = (metadata_used + alignment - 1) & ~(alignment - 1);
  if (start > sizeof(metadata) || size > sizeof(metadata) - start) {
    return NULL;
  }
  metadata_used = start + size;
  return metadata + start;
}

void boot_alloc_finish(void) {}

uintptr_t arch_phys_to_virt(uintptr_t phys) {
  return phys;
}

uintptr_t arch_virt_to_phys(uintptr_t virt) {
  return virt;
}

bool arch_interrupts_enabled(void) {
  return interrupts_enabled;
}

void arch_interrupts_disable(void) {
  interrupts_enabled = false;
}

void arch_interrupts_enable(void) {
  interrupts_enabled = true;
}

struct vmm_space* vmm_get_kernel_space(void) {
  return &kernel_space;
}

enum vmm_status vmm_translate(const struct vmm_space* space, uintptr_t virt,
                              uintptr_t* phys) {
  if (space != &kernel_space || phys == NULL || virt < (uintptr_t)ram ||
      virt >= (uintptr_t)ram + sizeof(ram)) {
    return VMM_ERROR;
  }
  *phys = virt + (gap_page != 0 && virt >= gap_page ? 4096 : 0);
  return VMM_OK;
}
