#include <iommu/driver.h>

#include <stdbool.h>
#include <arch/memory/layout.h>
#include <arch/timer.h>
#include <asm/mmio.h>
#include <asm/paging_info.h>
#include <common/memory.h>
#include <core/console.h>
#include <memory/budget.h>
#include <memory/kmem_cache.h>
#include <memory/pmm.h>
#include <memory/vmm.h>
#include <sync/spinlock.h>
#include <iommu/iommu.h>
#include "io_table.h"
#include "regs.h"

#define _CONSOLE_LOG_SUBJECT "iommu"

// Each queue occupies one page.
#define COMMAND_LOG2 8
#define COMMAND_COUNT (1u << COMMAND_LOG2)
#define FAULT_LOG2 7
#define FAULT_COUNT (1u << FAULT_LOG2)

// Above this many pages, invalidate the whole address space instead.
#define MAX_PAGE_INVALIDATIONS 64
#define TIMEOUT_US 1000000
#define MAX_LOGGED_FAULTS 8

// Zero is never allocated. The architecture allows up to 20 bits.
#define PSCID_COUNT 4096

struct command {
  uint64_t words[2];
};

struct fault_record {
  uint64_t header;
  uint64_t reserved;
  uint64_t iotval;
  uint64_t iotval2;
};

struct riscv_iommu {
  struct iommu iommu;
  uintptr_t regs;
  phys_addr_t phys_last;

  // Protects the directory, address-space identifiers and fault queue. Never
  // held while waiting for the command queue.
  struct spinlock lock;
  phys_addr_t directory;
  unsigned levels;
  bool extended;
  uint8_t pscids[PSCID_COUNT / 8];
  struct fault_record* faults;

  // Protects the command queue. Held until the submitted commands complete.
  struct spinlock command_lock;
  struct command* commands;
  uint32_t command_tail;
  // Set when invalidations may not have completed; cleared by a later fence.
  bool commands_stalled;
};

struct riscv_domain {
  struct iommu_domain domain;
  struct spinlock lock;
  phys_addr_t root;
  uint32_t pscid;
};

static struct kmem_cache iommu_cache;
static struct budget_cache domain_cache;

static struct riscv_iommu* to_riscv(struct iommu* iommu) {
  return (struct riscv_iommu*)iommu;
}

static struct riscv_domain* to_riscv_domain(struct iommu_domain* domain) {
  return (struct riscv_domain*)domain;
}

static uint64_t deadline_after_timeout(void) {
  return arch_timer_get_ticks() +
         arch_timer_nanos_to_ticks(TIMEOUT_US * 1000ULL);
}

static bool wait_register32(uintptr_t addr, uint32_t mask, uint32_t expected) {
  uint64_t deadline = deadline_after_timeout();
  while ((mmio_read32(addr) & mask) != expected) {
    if (arch_timer_get_ticks() > deadline) {
      return false;
    }
    arch_cpu_relax();
  }
  return true;
}

static bool alloc_page(const struct riscv_iommu* iommu, phys_addr_t* out) {
  // An I/O table root is also just a zeroed, reachable page.
  return io_table_create(NULL, iommu->phys_last, out) == IOMMU_OK;
}

static void drain_faults(struct riscv_iommu* iommu) {
  bool irq = spin_lock_irqsave(&iommu->lock);
  uint32_t head = mmio_read32(iommu->regs + REG_FQH_32) & (FAULT_COUNT - 1);
  uint32_t tail = mmio_read32(iommu->regs + REG_FQT_32) & (FAULT_COUNT - 1);
  size_t count = 0;
  while (head != tail) {
    const struct fault_record* record = &iommu->faults[head];
    if (count < MAX_LOGGED_FAULTS) {
      console_log(_CONSOLE_LOG_SUBJECT,
                  "DMA fault: device 0x%x, address 0x%zx, cause %u.\n",
                  FAULT_DEVICE(record->header), (size_t)record->iotval,
                  FAULT_CAUSE(record->header));
    }
    ++count;
    head = (head + 1) & (FAULT_COUNT - 1);
  }
  if (count > MAX_LOGGED_FAULTS) {
    console_log(_CONSOLE_LOG_SUBJECT, "%zu further DMA faults not shown.\n",
                count - MAX_LOGGED_FAULTS);
  }
  mmio_write32(iommu->regs + REG_FQH_32, head);

  // Recording stops on overflow until the write-one-to-clear bit is cleared.
  uint32_t status = mmio_read32(iommu->regs + REG_FQCSR_32);
  if ((status & (FQCSR_OVERFLOW | QCSR_MEMORY_FAULT)) != 0 &&
      (status & QCSR_BUSY) == 0) {
    mmio_write32(iommu->regs + REG_FQCSR_32,
                 QCSR_ENABLE | (status & (FQCSR_OVERFLOW | QCSR_MEMORY_FAULT)));
  }
  spin_unlock_irqrestore(&iommu->lock, irq);
}

static void push_command(struct riscv_iommu* iommu, uint64_t first,
                         uint64_t second) {
  iommu->commands[iommu->command_tail] = (struct command){{first, second}};
  iommu->command_tail = (iommu->command_tail + 1) & (COMMAND_COUNT - 1);
}

// Run commands followed by a fence, and wait for the fence. Success means all
// earlier commands, including those of a previously failed call, have taken
// effect and the memory accesses already processed are complete.
static enum iommu_result run_commands(struct riscv_iommu* iommu,
                                      const struct command* commands,
                                      size_t count) {
  bool irq = spin_lock_irqsave(&iommu->command_lock);
  enum iommu_result result = IOMMU_ERROR_INTERNAL;

  // The queue is empty here unless an earlier call failed.
  uint32_t head = mmio_read32(iommu->regs + REG_CQH_32) & (COMMAND_COUNT - 1);
  size_t used = (iommu->command_tail - head) & (COMMAND_COUNT - 1);
  if (count + 1 <= COMMAND_COUNT - 1 - used) {
    for (size_t i = 0; i < count; ++i) {
      push_command(iommu, commands[i].words[0], commands[i].words[1]);
    }
    push_command(iommu, CMD_IOFENCE_C | CMD_IOFENCE_PR | CMD_IOFENCE_PW, 0);
    mmio_write32(iommu->regs + REG_CQT_32, iommu->command_tail);

    uint64_t deadline = deadline_after_timeout();
    while (1) {
      head = mmio_read32(iommu->regs + REG_CQH_32) & (COMMAND_COUNT - 1);
      if (head == iommu->command_tail) {
        result = IOMMU_OK;
        break;
      }
      uint32_t status = mmio_read32(iommu->regs + REG_CQCSR_32);
      if ((status & (QCSR_MEMORY_FAULT | CQCSR_TIMEOUT | CQCSR_ILLEGAL)) != 0 ||
          arch_timer_get_ticks() > deadline) {
        console_log(_CONSOLE_LOG_SUBJECT,
                    "Command queue stalled (status 0x%x, head %u).\n", status,
                    head);
        break;
      }
      arch_cpu_relax();
    }
  }
  iommu->commands_stalled = result != IOMMU_OK;
  spin_unlock_irqrestore(&iommu->command_lock, irq);
  return result;
}

static bool commands_stalled(struct riscv_iommu* iommu) {
  bool irq = spin_lock_irqsave(&iommu->command_lock);
  bool stalled = iommu->commands_stalled;
  spin_unlock_irqrestore(&iommu->command_lock, irq);
  return stalled;
}

static struct command invalidate_space(uint32_t pscid) {
  return (struct command){
      {CMD_IOTINVAL_VMA | CMD_IOTINVAL_PSCV | CMD_IOTINVAL_PSCID(pscid), 0}};
}

// Find a device context, optionally creating the directory levels above it.
// The caller holds the lock.
static enum iommu_result find_context(struct riscv_iommu* iommu, uint32_t id,
                                      bool create, uint64_t** out) {
  unsigned leaf_bits = iommu->extended ? 6 : 7;
  unsigned id_bits = leaf_bits + 9 * (iommu->levels - 1);
  if (id_bits > 24) {
    id_bits = 24;
  }
  if (id >> id_bits != 0) {
    return IOMMU_ERROR_UNSUPPORTED;
  }
  uint64_t* table = (uint64_t*)arch_phys_to_virt(iommu->directory);
  for (unsigned level = iommu->levels - 1; level > 0; --level) {
    uint64_t* entry = &table[(id >> (leaf_bits + 9 * (level - 1))) & 511];
    if (!(*entry & DDTE_VALID)) {
      if (!create) {
        return IOMMU_ERROR_INVALID_INPUT;
      }
      phys_addr_t child;
      if (!alloc_page(iommu, &child)) {
        return IOMMU_ERROR_NO_MEMORY;
      }
      __atomic_store_n(entry, ((child >> PAGE_SHIFT) << PPN_SHIFT) | DDTE_VALID,
                       __ATOMIC_RELEASE);
    }
    table = (uint64_t*)arch_phys_to_virt((*entry >> PPN_SHIFT) << PAGE_SHIFT);
  }
  size_t words = iommu->extended ? DC_EXTENDED_WORDS : DC_BASE_WORDS;
  *out = &table[(id & ((1u << leaf_bits) - 1)) * words];
  return IOMMU_OK;
}

static uint64_t domain_fsc(const struct riscv_domain* domain) {
  return DC_FSC_SV39 | (domain->root >> PAGE_SHIFT);
}

static enum iommu_result riscv_domain_create(struct iommu* base,
                                             struct memory_budget* budget,
                                             struct iommu_domain** out) {
  struct riscv_iommu* iommu = to_riscv(base);
  struct riscv_domain* domain = budget_zalloc(budget, &domain_cache);
  if (domain == NULL) {
    return IOMMU_ERROR_NO_MEMORY;
  }
  if (io_table_create(budget, iommu->phys_last, &domain->root) != IOMMU_OK) {
    budget_free(budget, &domain_cache, domain);
    return IOMMU_ERROR_NO_MEMORY;
  }
  spinlock_init(&domain->lock);

  bool irq = spin_lock_irqsave(&iommu->lock);
  for (uint32_t id = 1; id < PSCID_COUNT; ++id) {
    if (!(iommu->pscids[id / 8] & (1u << (id % 8)))) {
      iommu->pscids[id / 8] |= (uint8_t)(1u << (id % 8));
      domain->pscid = id;
      break;
    }
  }
  spin_unlock_irqrestore(&iommu->lock, irq);
  if (domain->pscid == 0) {
    io_table_destroy(budget, domain->root);
    budget_free(budget, &domain_cache, domain);
    return IOMMU_ERROR_NO_MEMORY;
  }
  *out = &domain->domain;
  return IOMMU_OK;
}

static void riscv_domain_destroy(struct iommu_domain* base) {
  // Detaching already invalidated everything tagged with this PSCID.
  struct riscv_domain* domain = to_riscv_domain(base);
  struct riscv_iommu* iommu = to_riscv(base->iommu);
  io_table_destroy(base->budget, domain->root);
  bool irq = spin_lock_irqsave(&iommu->lock);
  iommu->pscids[domain->pscid / 8] &= (uint8_t)~(1u << (domain->pscid % 8));
  spin_unlock_irqrestore(&iommu->lock, irq);
  budget_free(base->budget, &domain_cache, domain);
}

static enum iommu_result riscv_attach(struct iommu_domain* base, uint32_t id) {
  struct riscv_domain* domain = to_riscv_domain(base);
  struct riscv_iommu* iommu = to_riscv(base->iommu);

  // A failed detach may have left this device's old context cached.
  if (commands_stalled(iommu) && run_commands(iommu, NULL, 0) != IOMMU_OK) {
    return IOMMU_ERROR_INTERNAL;
  }

  bool irq = spin_lock_irqsave(&iommu->lock);
  uint64_t* context;
  enum iommu_result result = find_context(iommu, id, true, &context);
  if (result == IOMMU_OK && (context[DC_TC] & DC_TC_VALID)) {
    result = IOMMU_ERROR_BUSY;
  }
  if (result == IOMMU_OK) {
    // The second stage and MSI translation stay off: their fields are zero.
    // Invalid entries are never cached, so no invalidation is needed.
    context[DC_TA] = DC_TA_PSCID(domain->pscid);
    context[DC_FSC] = domain_fsc(domain);
    __atomic_store_n(&context[DC_TC], DC_TC_VALID, __ATOMIC_RELEASE);
  }
  spin_unlock_irqrestore(&iommu->lock, irq);
  return result;
}

static enum iommu_result riscv_detach(struct iommu_domain* base, uint32_t id) {
  struct riscv_domain* domain = to_riscv_domain(base);
  struct riscv_iommu* iommu = to_riscv(base->iommu);

  bool irq = spin_lock_irqsave(&iommu->lock);
  uint64_t* context;
  enum iommu_result result = find_context(iommu, id, false, &context);
  if (result == IOMMU_OK && context[DC_FSC] != domain_fsc(domain)) {
    result = IOMMU_ERROR_INVALID_INPUT;
  }
  if (result == IOMMU_OK) {
    // The context may already be invalid when retrying after a failure.
    __atomic_store_n(&context[DC_TC], 0, __ATOMIC_RELEASE);
  }
  spin_unlock_irqrestore(&iommu->lock, irq);
  if (result != IOMMU_OK) {
    return result;
  }

  struct command commands[] = {
      {{CMD_IODIR_INVAL_DDT | CMD_IODIR_DV | CMD_IODIR_DID(id), 0}},
      invalidate_space(domain->pscid),
  };
  result = run_commands(iommu, commands, 2);
  drain_faults(iommu);
  return result;
}

static enum iommu_result riscv_map(struct iommu_domain* base, uint64_t iova,
                                   phys_addr_t phys, size_t size,
                                   unsigned permissions) {
  struct riscv_domain* domain = to_riscv_domain(base);
  phys_addr_t phys_last = to_riscv(base->iommu)->phys_last;
  if (phys > phys_last || size - 1 > phys_last - phys) {
    return IOMMU_ERROR_UNSUPPORTED;
  }
  bool irq = spin_lock_irqsave(&domain->lock);
  enum iommu_result result = io_table_map(base->budget, domain->root, phys_last,
                                          iova, phys, size, permissions);
  spin_unlock_irqrestore(&domain->lock, irq);
  return result;
}

static enum iommu_result riscv_unmap(struct iommu_domain* base, uint64_t iova,
                                     size_t size) {
  struct riscv_domain* domain = to_riscv_domain(base);
  struct riscv_iommu* iommu = to_riscv(base->iommu);
  bool irq = spin_lock_irqsave(&domain->lock);
  io_table_unmap(domain->root, iova, size);
  spin_unlock_irqrestore(&domain->lock, irq);

  struct command commands[MAX_PAGE_INVALIDATIONS];
  size_t count = size / PAGE_SIZE;
  if (count > MAX_PAGE_INVALIDATIONS) {
    commands[0] = invalidate_space(domain->pscid);
    count = 1;
  } else {
    for (size_t i = 0; i < count; ++i) {
      commands[i] = invalidate_space(domain->pscid);
      commands[i].words[0] |= CMD_IOTINVAL_AV;
      commands[i].words[1] = CMD_IOTINVAL_ADDR(iova + i * PAGE_SIZE);
    }
  }
  enum iommu_result result = run_commands(iommu, commands, count);
  drain_faults(iommu);
  return result;
}

static const struct iommu_ops riscv_ops = {
    .domain_create = riscv_domain_create,
    .domain_destroy = riscv_domain_destroy,
    .attach = riscv_attach,
    .detach = riscv_detach,
    .map = riscv_map,
    .unmap = riscv_unmap,
};

static bool wait_directory_idle(uintptr_t regs) {
  uint64_t deadline = deadline_after_timeout();
  while (mmio_read64(regs + REG_DDTP_64) & DDTP_BUSY) {
    if (arch_timer_get_ticks() > deadline) {
      return false;
    }
    arch_cpu_relax();
  }
  return true;
}

// Set the directory pointer, checking that the hardware accepted the mode.
static bool set_directory(uintptr_t regs, uint64_t mode, phys_addr_t root) {
  if (!wait_directory_idle(regs)) {
    return false;
  }
  mmio_write64(regs + REG_DDTP_64, ((root >> PAGE_SHIFT) << PPN_SHIFT) | mode);
  return wait_directory_idle(regs) &&
         (mmio_read64(regs + REG_DDTP_64) & DDTP_MODE_MASK) == mode;
}

static bool disable_queue(uintptr_t csr) {
  if (!wait_register32(csr, QCSR_BUSY, 0)) {
    return false;
  }
  mmio_write32(csr, 0);
  return wait_register32(csr, QCSR_ON | QCSR_BUSY, 0);
}

static bool enable_queue(uintptr_t regs, unsigned base_reg, unsigned index_reg,
                         unsigned csr_reg, phys_addr_t phys, unsigned log2) {
  uint64_t base = ((phys >> PAGE_SHIFT) << PPN_SHIFT) | (log2 - 1);
  mmio_write64(regs + base_reg, base);
  if (mmio_read64(regs + base_reg) != base) {
    return false;
  }
  // The software-owned index; enabling the queue resets the other one.
  mmio_write32(regs + index_reg, 0);
  mmio_write32(regs + csr_reg, QCSR_ENABLE);
  return wait_register32(regs + csr_reg, QCSR_ON | QCSR_BUSY, QCSR_ON);
}

// Returns NULL on success or the reason for failure. Pages allocated before a
// failure are not freed: the hardware may still hold their addresses.
static const char* start(struct riscv_iommu* iommu) {
  uintptr_t regs = iommu->regs;
  uint64_t caps = mmio_read64(regs + REG_CAPABILITIES_64);
  if (CAP_VERSION_MAJOR(caps) != 1) {
    return "unsupported version";
  }

  // Block all DMA first, then stop anything firmware left running.
  if (!set_directory(regs, DDTP_MODE_OFF, 0)) {
    return "cannot disable translation";
  }
  if (!disable_queue(regs + REG_CQCSR_32) ||
      !disable_queue(regs + REG_FQCSR_32) ||
      !disable_queue(regs + REG_PQCSR_32)) {
    return "cannot stop queues";
  }

  if (!(caps & CAP_SV39)) {
    return "no Sv39 support";
  }
  uint32_t features = mmio_read32(regs + REG_FCTL_32);
  if (features & (FCTL_BE | FCTL_GXL)) {
    mmio_write32(regs + REG_FCTL_32, features & ~(FCTL_BE | FCTL_GXL));
    if (mmio_read32(regs + REG_FCTL_32) & (FCTL_BE | FCTL_GXL)) {
      return "no little-endian 64-bit mode";
    }
  }
  iommu->phys_last = (1ULL << CAP_PAS(caps)) - 1;
  iommu->extended = (caps & CAP_MSI_FLAT) != 0;

  phys_addr_t commands;
  phys_addr_t faults;
  if (!alloc_page(iommu, &commands) || !alloc_page(iommu, &faults) ||
      !alloc_page(iommu, &iommu->directory)) {
    return "out of memory";
  }
  iommu->commands = (struct command*)arch_phys_to_virt(commands);
  iommu->faults = (struct fault_record*)arch_phys_to_virt(faults);
  if (!enable_queue(regs, REG_CQB_64, REG_CQT_32, REG_CQCSR_32, commands,
                    COMMAND_LOG2) ||
      !enable_queue(regs, REG_FQB_64, REG_FQH_32, REG_FQCSR_32, faults,
                    FAULT_LOG2)) {
    return "cannot start queues";
  }

  // Use the deepest directory available so that every device ID fits. An empty
  // directory still denies all DMA.
  for (unsigned levels = 3; levels > 0; --levels) {
    if (set_directory(regs, DDTP_MODE_LEVELS(levels), iommu->directory)) {
      iommu->levels = levels;
      console_log(_CONSOLE_LOG_SUBJECT,
                  "RISC-V IOMMU %u.%u ready (%u-level directory).\n",
                  (unsigned)CAP_VERSION_MAJOR(caps),
                  (unsigned)CAP_VERSION_MINOR(caps), levels);
      return NULL;
    }
    if (!set_directory(regs, DDTP_MODE_OFF, 0)) {
      break;
    }
  }
  return "no usable directory mode";
}

static bool init_caches(void) {
  static bool ready;
  if (!ready) {
    ready = kmem_cache_init(&iommu_cache, "riscv_iommu",
                            sizeof(struct riscv_iommu)) == 0 &&
            budget_cache_init(&domain_cache, sizeof(struct riscv_domain)) == 0;
  }
  return ready;
}

static void probe(uint32_t phandle, phys_addr_t phys, size_t size) {
  struct riscv_iommu* iommu =
      init_caches() ? kmem_cache_zalloc(&iommu_cache) : NULL;
  const char* error = "out of memory";
  if (iommu != NULL) {
    void* regs = size >= REGS_SIZE ? vmm_map_device(phys, REGS_SIZE) : NULL;
    error = "cannot map registers";
    if (regs != NULL) {
      iommu->regs = (uintptr_t)regs;
      spinlock_init(&iommu->lock);
      spinlock_init(&iommu->command_lock);
      error = start(iommu);
    }
  }
  if (error != NULL) {
    console_log(_CONSOLE_LOG_SUBJECT, "IOMMU at 0x%zx unusable: %s.\n",
                (size_t)phys, error);
    if (iommu != NULL) {
      kmem_cache_free(&iommu_cache, iommu);
    }
    return;
  }
  iommu->iommu = (struct iommu){
      .ops = &riscv_ops,
      .page_size = PAGE_SIZE,
      .iova_last = IO_TABLE_LAST,
      .firmware_id = phandle,
  };
  iommu_register(&iommu->iommu);
}

const struct iommu_fdt_driver riscv_iommu_fdt_driver = {
    .compatible = "riscv,iommu",
    .probe = probe,
};
