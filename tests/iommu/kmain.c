// Run in the separate iommu_tests.elf image with the run_iommu_tests target.
//
// Drives the DMA API against QEMU's RISC-V IOMMU and inspects the mappings with
// the IOMMU's debug translation registers. QEMU does not cache those translations,
// so device_test.c covers invalidation using real DMA.
#include <core/kmain.h>

#include <arch/memory/layout.h>
#include <arch/timer.h>
#include <asm/mmio.h>
#include <core/console.h>
#include <memory/init.h>
#include <memory/pmm.h>
#include <dma/config.h>
#include <dma/dma.h>
#include <iommu/fdt.h>
#include <iommu/init.h>
#include "iommu_test.h"
#include "sbi.h"

#define REG_TR_REQ_IOVA 0x258
#define REG_TR_REQ_CTL 0x260
#define REG_TR_RESPONSE 0x268
#define FAULT UINT64_MAX

// Translate as the device would, returning FAULT if access is denied.
static uint64_t translate(uint32_t device, uint64_t iova, bool write) {
  uintptr_t regs = arch_phys_to_virt(IOMMU_REGS_PHYS);
  mmio_write64(regs + REG_TR_REQ_IOVA, iova & ~4095ULL);
  mmio_write64(regs + REG_TR_REQ_CTL,
               ((uint64_t)device << 40) | (write ? 0 : 1ULL << 3) | 1);
  while (mmio_read64(regs + REG_TR_REQ_CTL) & 1) {}
  uint64_t response = mmio_read64(regs + REG_TR_RESPONSE);
  if (response & 1) {
    return FAULT;
  }
  CHECK(!(response & (1ULL << 9)));
  return (((response >> 10) & ((1ULL << 44) - 1)) << 12) | (iova & 4095);
}

static struct fdt_node find_pci_bridge(const void* dtb) {
  struct fdt_node node;
  CHECK(fdt_root(dtb, &node) == 0 && fdt_first_child(dtb, &node, &node) == 0);
  while (!fdt_node_name_is(dtb, &node, "soc")) {
    CHECK(fdt_next_sibling(dtb, &node, &node) == 0);
  }
  CHECK(fdt_first_child(dtb, &node, &node) == 0);
  while (!fdt_is_compatible(dtb, &node, "pci-host-ecam-generic")) {
    CHECK(fdt_next_sibling(dtb, &node, &node) == 0);
  }
  return node;
}

static void translation_test(const void* dtb, const struct fdt_node* bridge) {
  // The highest requester ID needs every directory level.
  const uint32_t device = 0xffff;
  const uint32_t other = 0x0008;
  struct iommu_endpoint endpoint;
  CHECK(iommu_fdt_pci_endpoint(dtb, bridge, device, &endpoint) ==
        IOMMU_FDT_TRANSLATED);
  CHECK(endpoint.iommu != NULL && endpoint.id == device);
  CHECK(iommu_find(0xdeadbeef) == NULL);

  // Unattached devices are denied.
  CHECK(translate(device, 0x1000, false) == FAULT);

  struct dma_device_config config = {
      .address_mask = UINT32_MAX, .coherent = true, .iommu = &endpoint};
  struct dma_ctx* ctx;
  struct dma_ctx* second;
  CHECK(dma_ctx_create(&config, &ctx) == DMA_OK);
  CHECK(dma_ctx_create(&config, &second) == DMA_ERROR_BUSY);
  CHECK(translate(device, 0x1000, false) == FAULT);

  // Coherent buffers are readable and writable by their device only.
  struct dma_buffer* buffer;
  CHECK(dma_alloc_coherent(ctx, 3 * 4096, 4096, &buffer) == DMA_OK);
  dma_addr_t addr = dma_buffer_device_addr(buffer);
  uintptr_t phys = dma_buffer_phys_addr(buffer);
  for (size_t offset = 0; offset < 3 * 4096; offset += 4096) {
    CHECK(translate(device, addr + offset, false) == phys + offset);
    CHECK(translate(device, addr + offset, true) == phys + offset);
  }
  CHECK(translate(device, addr + 3 * 4096, false) == FAULT);
  CHECK(translate(other, addr, false) == FAULT);

  // A second device sees its own address space at the same address.
  struct iommu_endpoint other_endpoint = {.iommu = endpoint.iommu, .id = other};
  config.iommu = &other_endpoint;
  CHECK(dma_ctx_create(&config, &second) == DMA_OK);
  struct dma_buffer* other_buffer;
  CHECK(dma_alloc_coherent(second, 4096, 4096, &other_buffer) == DMA_OK);
  CHECK(dma_buffer_device_addr(other_buffer) == addr);
  CHECK(translate(other, addr, true) == dma_buffer_phys_addr(other_buffer));
  CHECK(translate(device, addr, true) == phys);

  // Freeing removes translations without disturbing the other device.
  CHECK(dma_free_coherent(buffer) == DMA_OK);
  for (size_t offset = 0; offset < 3 * 4096; offset += 4096) {
    CHECK(translate(device, addr + offset, false) == FAULT);
  }
  CHECK(translate(other, addr, true) == dma_buffer_phys_addr(other_buffer));

  // Direction limits access, and a reused address reaches the new memory.
  uintptr_t frames;
  CHECK(pmm_alloc(2, &frames) == PMM_OK);
  struct dma_memory memory = {.cpu_addr = (void*)arch_phys_to_virt(frames + 16),
                              .size = 4096};
  struct dma_mapping* mapping;
  CHECK(dma_map(ctx, &memory, DMA_TO_DEVICE, &mapping) == DMA_OK);
  CHECK(dma_mapping_device_addr(mapping) == addr + 16);
  CHECK(translate(device, addr + 16, false) == frames + 16);
  CHECK(translate(device, addr + 4096, false) == frames + 4096);
  CHECK(translate(device, addr + 16, true) == FAULT);
  CHECK(dma_unmap(mapping) == DMA_OK);
  CHECK(dma_map(ctx, &memory, DMA_FROM_DEVICE, &mapping) == DMA_OK);
  CHECK(translate(device, addr + 16, true) == frames + 16);
  CHECK(dma_unmap(mapping) == DMA_OK);
  CHECK(translate(device, addr + 16, true) == FAULT);
  CHECK(pmm_free(frames, 2) == PMM_OK);

  // Ranges too large for per-page invalidation, crossing a 2 MiB table.
  const size_t large = 600 * 4096;
  CHECK(dma_alloc_coherent(ctx, large, 4096, &buffer) == DMA_OK);
  phys = dma_buffer_phys_addr(buffer);
  addr = dma_buffer_device_addr(buffer);
  CHECK(translate(device, addr, true) == phys);
  CHECK(translate(device, addr + large - 1, true) == phys + large - 1);
  CHECK(dma_free_coherent(buffer) == DMA_OK);
  CHECK(translate(device, addr, false) == FAULT);
  CHECK(translate(device, addr + large - 1, false) == FAULT);

  // Enough operations to wrap the command queue.
  for (size_t i = 0; i < 300; ++i) {
    CHECK(dma_alloc_coherent(ctx, 4096, 4096, &buffer) == DMA_OK);
    addr = dma_buffer_device_addr(buffer);
    CHECK(translate(device, addr, true) == dma_buffer_phys_addr(buffer));
    CHECK(dma_free_coherent(buffer) == DMA_OK);
    CHECK(translate(device, addr, true) == FAULT);
  }

  // Destroying a context denies the device again and allows a new one.
  CHECK(dma_ctx_destroy(ctx) == DMA_OK);
  CHECK(translate(device, addr, false) == FAULT);
  config.iommu = &endpoint;
  CHECK(dma_ctx_create(&config, &ctx) == DMA_OK);
  CHECK(dma_alloc_coherent(ctx, 4096, 4096, &buffer) == DMA_OK);
  CHECK(translate(device, dma_buffer_device_addr(buffer), true) ==
        dma_buffer_phys_addr(buffer));
  CHECK(dma_free_coherent(buffer) == DMA_OK);
  CHECK(dma_ctx_destroy(ctx) == DMA_OK);
  CHECK(dma_free_coherent(other_buffer) == DMA_OK);
  CHECK(dma_ctx_destroy(second) == DMA_OK);
}

void kmain(struct entry_info entry_info) {
  arch_timer_init(&entry_info.device_discovery);
  init_virtual_memory(entry_info.device_discovery);
  iommu_init(&entry_info.device_discovery);
  const void* dtb =
      (const void*)arch_phys_to_virt(entry_info.device_discovery.dtb_phys);
  struct fdt_node bridge = find_pci_bridge(dtb);
  translation_test(dtb, &bridge);
  iommu_device_test(dtb, &bridge);
  console_log("iommu_test", "All IOMMU tests passed.\n");
  sbi_system_reset(SBI_SRST_RESET_TYPE_SHUTDOWN, SBI_SRST_RESET_REASON_NONE);
  kpanic("Test image failed to shut down");
}
