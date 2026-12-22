#include "./paging_hw.h"
#include <sbi.h>
#include <asm/paging_info.h>
#include <core/panic.h>

size_t riscv64_paging_probe_asids(void) {
  uint64_t original;
  uint64_t observed;
  __asm__ volatile("csrr %0, satp" : "=r"(original));
  uint64_t probe = original | (0xffffULL << 44);
  __asm__ volatile(
      "csrw satp, %1\n\tcsrr %0, satp\n\tcsrw satp, %2\n\tsfence.vma zero, zero"
      : "=&r"(observed)
      : "r"(probe), "r"(original)
      : "memory");
  return (observed >> 44) & 0xffffULL;
}

void riscv64_paging_activate(phys_addr_t root, size_t tag) {
  uint64_t satp =
      (8ULL << 60) | ((tag & 0xffffULL) << 44) | (root >> PAGE_SHIFT);
  uint64_t current_satp;
  __asm__ volatile("csrr %0, satp" : "=r"(current_satp));
  if (current_satp == satp) {
    return;
  }

  __asm__ volatile("csrw satp, %0" : : "r"(satp) : "memory");

  // Allocated ASIDs remain bound to their roots until a synchronous all-hart
  // flush at destruction. ASID zero can be shared, so fence every switch to it.
  if (tag == 0) {
    __asm__ volatile("sfence.vma zero, zero" ::: "memory");
  }
}

void arch_paging_flush_all(void) {
  // Publish stores before asking other harts to invalidate their translations.
  // SBI RFENCE runs in machine mode, so remote harts can service it while
  // spinning on paging_lock with supervisor interrupts disabled.
  __asm__ volatile("fence rw, rw\n\tsfence.vma zero, zero" ::: "memory");
  // hart_mask_base=-1 selects all available harts; size=-1 flushes all VAs.
  struct sbi_ret result = sbi_remote_sfence_vma(0, ~0UL, 0, ~0UL);
  if (result.error != SBI_SUCCESS) {
    // Never return page-table frames to the PMM after an incomplete shootdown.
    kpanic("SBI TLB shootdown failed (%ld)", result.error);
  }
}

void arch_paging_flush_page(virt_addr_t virt) {
  (void)virt;
  // Use the conservative all-address/all-ASID operation for shared mappings
  // and large leaves as well as base pages.
  arch_paging_flush_all();
}

void arch_paging_flush_tag(size_t tag) {
  if (tag == 0) {
    arch_paging_flush_all();
    return;
  }

  __asm__ volatile("fence rw, rw\n\tsfence.vma zero, %0"
                   :
                   : "r"(tag)
                   : "memory");
  struct sbi_ret result = sbi_remote_sfence_vma_asid(0, ~0UL, 0, ~0UL, tag);
  if (result.error != SBI_SUCCESS) {
    kpanic("SBI TLB shootdown failed (%ld)", result.error);
  }
}
