// Real DMA from QEMU's iommu-testdev PCI device (QEMU 11 or later). Unlike debug
// translations, its accesses fill the IOMMU's translation cache, so these checks
// fail if an invalidation is missing.
#include <arch/memory/layout.h>
#include <asm/mmio.h>
#include <memory/pmm.h>
#include <memory/vmm.h>
#include <dma/config.h>
#include <dma/dma.h>
#include <iommu/fdt.h>
#include "iommu_test.h"

#define REG_FQH 0x30
#define REG_FQT 0x34

// PCI address 00:01.0. BAR 0 is placed at the start of the bridge's window.
#define TESTDEV_ID 0x0008
#define CONFIG_PHYS (0x30000000 + (TESTDEV_ID << 12))
#define BAR_PHYS 0x40000000
#define PCI_IDENTITY 0x00051b36
#define PCI_COMMAND 0x04
#define PCI_COMMAND_MEMORY_AND_MASTER 0x6
#define PCI_BAR0 0x10

#define DEV_TRIGGER 0x00
#define DEV_IOVA_LOW 0x04
#define DEV_IOVA_HIGH 0x08
#define DEV_LENGTH 0x0c
#define DEV_RESULT 0x10
#define DEV_ARM 0x14
#define DEV_PHYS_LOW 0x1c
#define DEV_PHYS_HIGH 0x20
#define RESULT_WRITE_FAILED 0xdead0002u
#define WRITE_PATTERN 0x12345678u

#define HELD_FRAMES 16

static uintptr_t device;

static void device_init(void) {
  uintptr_t config = (uintptr_t)vmm_map_device(CONFIG_PHYS, 4096);
  device = (uintptr_t)vmm_map_device(BAR_PHYS, 4096);
  CHECK(config != 0 && device != 0);
  CHECK(mmio_read32(config) == PCI_IDENTITY);
  mmio_write32(config + PCI_BAR0, BAR_PHYS);
  mmio_write32(config + PCI_COMMAND, PCI_COMMAND_MEMORY_AND_MASTER);
}

// Make the device write one word. Returns whether the write was allowed, having
// checked that memory at phys changed only in that case.
static bool device_write(uint64_t iova, uintptr_t phys) {
  volatile uint32_t* target = (volatile uint32_t*)arch_phys_to_virt(phys);
  *target = 0;
  mmio_write32(device + DEV_IOVA_LOW, (uint32_t)iova);
  mmio_write32(device + DEV_IOVA_HIGH, (uint32_t)(iova >> 32));
  mmio_write32(device + DEV_PHYS_LOW, (uint32_t)phys);
  mmio_write32(device + DEV_PHYS_HIGH, (uint32_t)(phys >> 32));
  mmio_write32(device + DEV_LENGTH, 4);
  mmio_write32(device + DEV_ARM, 1);
  mmio_read32(device + DEV_TRIGGER);
  uint32_t result = mmio_read32(device + DEV_RESULT);
  CHECK(result == 0 || result == RESULT_WRITE_FAILED);
  CHECK(*target == (result == 0 ? WRITE_PATTERN : 0));
  return result == 0;
}

void iommu_device_test(const void* dtb, const struct fdt_node* bridge) {
  struct iommu_endpoint endpoint;
  CHECK(iommu_fdt_pci_endpoint(dtb, bridge, TESTDEV_ID, &endpoint) ==
        IOMMU_FDT_TRANSLATED);
  device_init();

  // Without a context, the device cannot reach physical memory.
  uintptr_t spare;
  CHECK(pmm_alloc(1, &spare) == PMM_OK);
  CHECK(!device_write(spare, spare));

  struct dma_device_config config = {
      .address_mask = UINT64_MAX >> 1, .coherent = true, .iommu = &endpoint};
  struct dma_ctx* ctx;
  struct dma_buffer* buffer;
  CHECK(dma_ctx_create(&config, &ctx) == DMA_OK);

  // Per-page, then whole-space invalidation. Write to every page first so that
  // its translation is cached when the buffer is freed.
  const size_t page_counts[] = {3, 100};
  for (size_t i = 0; i < 2; ++i) {
    size_t size = page_counts[i] * 4096;
    CHECK(dma_alloc_coherent(ctx, size, 4096, &buffer) == DMA_OK);
    dma_addr_t addr = dma_buffer_device_addr(buffer);
    uintptr_t phys = dma_buffer_phys_addr(buffer);
    for (size_t offset = 8; offset < size; offset += 4096) {
      CHECK(device_write(addr + offset, phys + offset));
    }
    CHECK(dma_free_coherent(buffer) == DMA_OK);
    for (size_t offset = 8; offset < size; offset += 4096) {
      CHECK(!device_write(addr + offset, phys + offset));
    }
  }

  // Memory mapped for reading rejects writes.
  struct dma_memory memory = {.cpu_addr = (void*)arch_phys_to_virt(spare),
                              .size = 4096};
  struct dma_mapping* mapping;
  CHECK(dma_map(ctx, &memory, DMA_TO_DEVICE, &mapping) == DMA_OK);
  CHECK(!device_write(dma_mapping_device_addr(mapping), spare));
  CHECK(dma_unmap(mapping) == DMA_OK);

  // Replacing the context must drop the cached one. Occupy the frames it freed
  // so that the new page tables cannot land at the old address by chance.
  CHECK(dma_ctx_destroy(ctx) == DMA_OK);
  uintptr_t held[HELD_FRAMES];
  for (size_t i = 0; i < HELD_FRAMES; ++i) {
    CHECK(pmm_alloc(1, &held[i]) == PMM_OK);
  }
  CHECK(dma_ctx_create(&config, &ctx) == DMA_OK);
  CHECK(dma_alloc_coherent(ctx, 4096, 4096, &buffer) == DMA_OK);
  CHECK(device_write(dma_buffer_device_addr(buffer),
                     dma_buffer_phys_addr(buffer)));
  CHECK(dma_free_coherent(buffer) == DMA_OK);
  CHECK(dma_ctx_destroy(ctx) == DMA_OK);
  for (size_t i = 0; i < HELD_FRAMES; ++i) {
    CHECK(pmm_free(held[i], 1) == PMM_OK);
  }
  CHECK(pmm_free(spare, 1) == PMM_OK);

  // The driver consumed the fault records produced above.
  uintptr_t regs = arch_phys_to_virt(IOMMU_REGS_PHYS);
  CHECK(mmio_read32(regs + REG_FQH) == mmio_read32(regs + REG_FQT));
}
