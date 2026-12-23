#pragma once

#include <stdint.h>
#include <core/kmain.h>
#include <memory/regions.h>

// Translate an address in the fixed higher-half kernel mapping. The selected
// architecture supplies the implementation; this does not walk page tables.
uintptr_t arch_kernel_virt_to_phys(uintptr_t virt);
uintptr_t arch_kernel_phys_to_virt(uintptr_t phys);

// Higher-Half Direct Map (HHDM) base address (Sv39 Slot 256).
#define HHDM_BASE 0xffffffc000000000ULL

// Kernel stacks are mapped here, above the direct map. The trap entry code knows
// these values as well.
#define KERNEL_STACKS_BASE 0xffffffe000000000ULL
#define KERNEL_STACKS_SIZE (64ULL << 30)
#define KERNEL_STACK_SIZE (16ULL << 10)

// Translate between physical addresses and their Higher-Half Direct Map virtual addresses.
uintptr_t arch_phys_to_virt(uintptr_t phys);
uintptr_t arch_virt_to_phys(uintptr_t virt);

// Physical bounds emitted by the selected architecture's linker script.
extern const uintptr_t kernel_physical_start;
extern const uintptr_t kernel_physical_end;

// ELF segment boundaries emitted by the selected architecture's linker script.
extern char text_start[];
extern char text_end[];
extern char rodata_start[];
extern char rodata_end[];
extern char data_start[];
extern char data_end[];
extern char bss_start[];
extern char bss_end[];
extern char stack_top[];
extern char kernel_end[];

extern char kernel_text_start[];
extern char kernel_text_end[];
extern char kernel_rodata_start[];
extern char kernel_rodata_end[];
extern char kernel_data_start[];
extern char kernel_data_end[];
extern char kernel_bss_start[];
extern char kernel_bss_end[];

enum arch_memory_map_error {
  ARCH_MEMORY_MAP_OK = 0,
  ARCH_MEMORY_MAP_INVALID = -1,
  ARCH_MEMORY_MAP_NO_SPACE = -2,
};

struct memory_map {
  struct memory_region* available;
  size_t available_capacity;
  size_t available_count;

  struct memory_region* reserved;
  size_t reserved_capacity;
  size_t reserved_count;

  // The highest physical address found.
  size_t max_phys_addr;
  // The smallest physical address found.
  size_t min_phys_addr;
};

int arch_get_memory_map(
    const struct device_discovery_info device_discovery_info,
    struct memory_map* memory_map);
