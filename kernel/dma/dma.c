#include <dma/config.h>

#include <arch/memory/layout.h>
#include <common/memory.h>
#include <memory/budget.h>
#include <memory/frame.h>
#include <memory/kmem_cache.h>
#include <memory/pmm.h>
#include <memory/vmm.h>
#include <sync/spinlock.h>
#include <iommu/iommu.h>
#include "iova.h"

struct dma_ctx {
  dma_addr_t address_mask;
  bool coherent;

  // Direct contexts, where domain is NULL.
  struct dma_range* ranges;
  size_t range_count;

  struct memory_budget* budget;

  // IOMMU contexts.
  struct iommu_domain* domain;
  uint32_t endpoint_id;
  struct iova_space iova;

  // Backing for ranges or reserved IOVA nodes; no frames when neither exists.
  uintptr_t table_phys;
  size_t table_frames;

  // Protects references, live_objects and iova.
  struct spinlock lock;
  size_t references;
  size_t live_objects;
};

struct dma_buffer {
  struct dma_ctx* ctx;
  void* cpu_addr;
  dma_addr_t device_addr;
  uintptr_t phys;
  size_t size;
  size_t frames;
  struct iova_range iova;
};

struct dma_mapping {
  struct memory_budget* budget;
  struct dma_ctx* ctx;
  dma_addr_t device_addr;
  size_t size;
  struct iova_range iova;
};

static struct spinlock cache_init_lock = SPINLOCK_INIT;
static bool caches_ready;
static struct budget_cache ctx_cache;
static struct kmem_cache buffer_cache;
static struct budget_cache mapping_cache;

static bool is_power_of_two(size_t value) {
  return value != 0 && (value & (value - 1)) == 0;
}

static bool ranges_valid(const struct dma_range* ranges, size_t count) {
  if (ranges == NULL || count == 0 ||
      count > SIZE_MAX / sizeof(struct dma_range)) {
    return false;
  }
  for (size_t i = 0; i < count; ++i) {
    const struct dma_range* range = &ranges[i];
    if (range->size == 0 || range->size > UINTPTR_MAX - range->phys_start ||
        range->size > UINT64_MAX - range->device_start) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      const struct dma_range* other = &ranges[j];
      if ((range->phys_start < other->phys_start + other->size &&
           other->phys_start < range->phys_start + range->size) ||
          (range->device_start < other->device_start + other->size &&
           other->device_start < range->device_start + range->size)) {
        return false;
      }
    }
  }
  return true;
}

static bool init_caches(void) {
  bool irq = spin_lock_irqsave(&cache_init_lock);
  if (!caches_ready) {
    if (budget_cache_init(&ctx_cache, sizeof(struct dma_ctx)) != 0 ||
        kmem_cache_init(&buffer_cache, "dma_buffer",
                        sizeof(struct dma_buffer)) != 0 ||
        budget_cache_init(&mapping_cache, sizeof(struct dma_mapping)) != 0) {
      spin_unlock_irqrestore(&cache_init_lock, irq);
      return false;
    }
    caches_ready = true;
  }
  spin_unlock_irqrestore(&cache_init_lock, irq);
  return true;
}

static void ctx_add_object(struct dma_ctx* ctx) {
  bool irq = spin_lock_irqsave(&ctx->lock);
  ++ctx->live_objects;
  spin_unlock_irqrestore(&ctx->lock, irq);
}

static enum dma_result ctx_teardown(struct dma_ctx* ctx);

static void ctx_remove_object(struct dma_ctx* ctx) {
  bool irq = spin_lock_irqsave(&ctx->lock);
  --ctx->live_objects;
  bool last = ctx->live_objects == 0 && ctx->references == 0;
  spin_unlock_irqrestore(&ctx->lock, irq);
  if (last) {
    ctx_teardown(ctx);
  }
}

static bool direct_address(const struct dma_ctx* ctx, uintptr_t phys,
                           size_t size, dma_addr_t* out) {
  for (size_t i = 0; i < ctx->range_count; ++i) {
    const struct dma_range* range = &ctx->ranges[i];
    if (phys < range->phys_start || size > range->size ||
        phys - range->phys_start > range->size - size) {
      continue;
    }
    dma_addr_t addr = range->device_start + phys - range->phys_start;
    if (addr > ctx->address_mask || size - 1 > ctx->address_mask - addr) {
      continue;
    }
    *out = addr;
    return true;
  }
  return false;
}

static enum dma_result from_iommu_result(enum iommu_result result) {
  switch (result) {
    case IOMMU_OK:
      return DMA_OK;
    case IOMMU_ERROR_INVALID_INPUT:
      return DMA_ERROR_INVALID_INPUT;
    case IOMMU_ERROR_NO_MEMORY:
      return DMA_ERROR_NO_MEMORY;
    case IOMMU_ERROR_UNSUPPORTED:
      return DMA_ERROR_UNSUPPORTED;
    case IOMMU_ERROR_BUSY:
      return DMA_ERROR_BUSY;
    default:
      return DMA_ERROR_INTERNAL;
  }
}

// Reserve device addresses and count the owning object as live.
static enum dma_result ctx_alloc_iova(struct dma_ctx* ctx, size_t size,
                                      size_t alignment,
                                      struct iova_range* range) {
  if (alignment > ctx->iova.last || size - 1 > ctx->iova.last - alignment) {
    return DMA_ERROR_NOT_ADDRESSABLE;
  }
  bool irq = spin_lock_irqsave(&ctx->lock);
  bool allocated = iova_alloc(&ctx->iova, size, alignment, range);
  if (allocated) {
    ++ctx->live_objects;
  }
  spin_unlock_irqrestore(&ctx->lock, irq);
  return allocated ? DMA_OK : DMA_ERROR_NO_MEMORY;
}

static void ctx_release_iova(struct dma_ctx* ctx, struct iova_range* range) {
  bool irq = spin_lock_irqsave(&ctx->lock);
  iova_release(&ctx->iova, range);
  spin_unlock_irqrestore(&ctx->lock, irq);
}

static enum dma_result unmap_iova(struct dma_ctx* ctx,
                                  const struct iova_range* range) {
  size_t size = (size_t)(range->last - range->start) + 1;
  return from_iommu_result(iommu_unmap(ctx->domain, range->start, size));
}

static enum dma_result ctx_alloc_table(struct dma_ctx* ctx, size_t count,
                                       size_t item_size) {
  if (count > (SIZE_MAX - (PMM_FRAME_SIZE - 1)) / item_size) {
    return DMA_ERROR_INVALID_INPUT;
  }
  size_t frames = (count * item_size + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
  if (frames != 0 &&
      budget_pmm_alloc(ctx->budget, frames, &ctx->table_phys) != PMM_OK) {
    return DMA_ERROR_NO_MEMORY;
  }
  ctx->table_frames = frames;
  return DMA_OK;
}

static void ctx_free_table(struct dma_ctx* ctx) {
  if (ctx->table_frames != 0) {
    budget_pmm_free(ctx->budget, ctx->table_phys, ctx->table_frames);
    ctx->table_frames = 0;
  }
}

static enum dma_result init_direct(struct dma_ctx* ctx,
                                   const struct dma_device_config* config) {
  if (!ranges_valid(config->ranges, config->range_count)) {
    return DMA_ERROR_INVALID_INPUT;
  }
  enum dma_result result =
      ctx_alloc_table(ctx, config->range_count, sizeof(struct dma_range));
  if (result != DMA_OK) {
    return result;
  }
  ctx->ranges = (struct dma_range*)arch_phys_to_virt(ctx->table_phys);
  ctx->range_count = config->range_count;
  for (size_t i = 0; i < ctx->range_count; ++i) {
    ctx->ranges[i] = config->ranges[i];
  }
  return DMA_OK;
}

static enum dma_result init_iommu(struct dma_ctx* ctx,
                                  const struct dma_device_config* config) {
  struct iommu* iommu = config->iommu->iommu;
  // Allocations are made in whole frames, so the IOMMU must be able to map one.
  if (iommu == NULL || iommu->page_size > PMM_FRAME_SIZE) {
    return DMA_ERROR_UNSUPPORTED;
  }
  if (config->reserved_count != 0 && config->reserved == NULL) {
    return DMA_ERROR_INVALID_INPUT;
  }
  for (size_t i = 0; i < config->reserved_count; ++i) {
    const struct dma_reserved_range* reserved = &config->reserved[i];
    if (reserved->size == 0 ||
        reserved->size - 1 > UINT64_MAX - reserved->start) {
      return DMA_ERROR_INVALID_INPUT;
    }
  }

  enum dma_result result =
      ctx_alloc_table(ctx, config->reserved_count, sizeof(struct iova_range));
  if (result != DMA_OK) {
    return result;
  }
  ctx->iova.last = iommu->iova_last < ctx->address_mask ? iommu->iova_last
                                                        : ctx->address_mask;
  for (size_t i = 0; i < config->reserved_count; ++i) {
    struct iova_range* node =
        (struct iova_range*)arch_phys_to_virt(ctx->table_phys) + i;
    node->start = config->reserved[i].start;
    node->last = node->start + (config->reserved[i].size - 1);
    iova_reserve(&ctx->iova, node);
  }

  struct iommu_domain* domain;
  enum iommu_result iommu_res =
      iommu_domain_create(iommu, ctx->budget, &domain);
  if (iommu_res == IOMMU_OK) {
    iommu_res = iommu_attach(domain, config->iommu->id);
    if (iommu_res != IOMMU_OK) {
      iommu_domain_destroy(domain);
    }
  }
  if (iommu_res != IOMMU_OK) {
    ctx_free_table(ctx);
    return from_iommu_result(iommu_res);
  }
  ctx->domain = domain;
  ctx->endpoint_id = config->iommu->id;
  return DMA_OK;
}

enum dma_result dma_ctx_create(const struct dma_device_config* config,
                               struct dma_ctx** out) {
  if (config == NULL || out == NULL || config->address_mask == 0 ||
      (config->address_mask & (config->address_mask + 1)) != 0) {
    return DMA_ERROR_INVALID_INPUT;
  }
  *out = NULL;
  if (!init_caches()) {
    return DMA_ERROR_INTERNAL;
  }

  struct dma_ctx* ctx = budget_zalloc(config->budget, &ctx_cache);
  if (ctx == NULL) {
    return DMA_ERROR_NO_MEMORY;
  }
  ctx->budget = config->budget;
  ctx->address_mask = config->address_mask;
  ctx->coherent = config->coherent;
  ctx->references = 1;
  spinlock_init(&ctx->lock);
  enum dma_result result = config->iommu != NULL ? init_iommu(ctx, config)
                                                 : init_direct(ctx, config);
  if (result != DMA_OK) {
    budget_free(config->budget, &ctx_cache, ctx);
    return result;
  }
  *out = ctx;
  return DMA_OK;
}

// Nothing else may use the context, unless this fails.
static enum dma_result ctx_teardown(struct dma_ctx* ctx) {
  if (ctx->domain != NULL) {
    enum iommu_result result = iommu_detach(ctx->domain, ctx->endpoint_id);
    if (result != IOMMU_OK) {
      return from_iommu_result(result);
    }
    iommu_domain_destroy(ctx->domain);
    ctx->domain = NULL;
  }
  ctx_free_table(ctx);
  return budget_free(ctx->budget, &ctx_cache, ctx) == 0 ? DMA_OK
                                                        : DMA_ERROR_INTERNAL;
}

enum dma_result dma_ctx_destroy(struct dma_ctx* ctx) {
  if (ctx == NULL) {
    return DMA_ERROR_INVALID_INPUT;
  }
  bool irq = spin_lock_irqsave(&ctx->lock);
  bool busy = ctx->live_objects != 0 || ctx->references != 1;
  spin_unlock_irqrestore(&ctx->lock, irq);
  return busy ? DMA_ERROR_BUSY : ctx_teardown(ctx);
}

void dma_ctx_retain(struct dma_ctx* ctx) {
  bool irq = spin_lock_irqsave(&ctx->lock);
  ++ctx->references;
  spin_unlock_irqrestore(&ctx->lock, irq);
}

void dma_ctx_release(struct dma_ctx* ctx) {
  bool irq = spin_lock_irqsave(&ctx->lock);
  --ctx->references;
  bool last = ctx->live_objects == 0 && ctx->references == 0;
  spin_unlock_irqrestore(&ctx->lock, irq);
  if (last) {
    ctx_teardown(ctx);
  }
}

static enum dma_result alloc_coherent_iommu(struct dma_ctx* ctx,
                                            struct dma_buffer* buffer,
                                            size_t alignment) {
  // The buffer has a single CPU address in the direct map, so it must be
  // contiguous even though the IOMMU does not need it to be.
  enum pmm_result pmm_res =
      alignment == PMM_FRAME_SIZE
          ? pmm_alloc(buffer->frames, &buffer->phys)
          : pmm_alloc_in_range(buffer->frames, 0, UINTPTR_MAX, alignment,
                               &buffer->phys);
  if (pmm_res != PMM_OK) {
    return DMA_ERROR_NO_MEMORY;
  }
  size_t bytes = buffer->frames * PMM_FRAME_SIZE;
  enum dma_result result = ctx_alloc_iova(ctx, bytes, alignment, &buffer->iova);
  if (result != DMA_OK) {
    pmm_free(buffer->phys, buffer->frames);
    return result;
  }
  buffer->ctx = ctx;
  buffer->device_addr = buffer->iova.start;
  buffer->cpu_addr = (void*)arch_phys_to_virt(buffer->phys);
  memory_set(buffer->cpu_addr, 0, bytes);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return from_iommu_result(iommu_map(ctx->domain, buffer->iova.start,
                                     buffer->phys, bytes,
                                     IOMMU_READ | IOMMU_WRITE));
}

enum dma_result dma_alloc_coherent(struct dma_ctx* ctx, size_t size,
                                   size_t alignment, struct dma_buffer** out) {
  if (ctx == NULL || out == NULL || size == 0 || !is_power_of_two(alignment) ||
      size > SIZE_MAX - (PMM_FRAME_SIZE - 1)) {
    return DMA_ERROR_INVALID_INPUT;
  }
  *out = NULL;
  if (!ctx->coherent) {
    return DMA_ERROR_UNSUPPORTED;
  }
  if ((arch_phys_to_virt(0) & (alignment - 1)) != 0) {
    return DMA_ERROR_UNSUPPORTED;
  }
  size_t frames = (size + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
  size_t frame_bytes = frames * PMM_FRAME_SIZE;
  size_t phys_alignment =
      alignment > PMM_FRAME_SIZE ? alignment : PMM_FRAME_SIZE;
  struct dma_buffer* buffer = kmem_cache_zalloc(&buffer_cache);
  if (buffer == NULL) {
    return DMA_ERROR_NO_MEMORY;
  }
  buffer->size = size;
  buffer->frames = frames;

  if (ctx->domain != NULL) {
    enum dma_result result = alloc_coherent_iommu(ctx, buffer, phys_alignment);
    if (result == DMA_OK) {
      *out = buffer;
    } else if (buffer->ctx == NULL) {
      kmem_cache_free(&buffer_cache, buffer);
    } else if (dma_free_coherent(buffer) != DMA_OK) {
      // Part of the buffer may still be mapped. Leak it, which also keeps the
      // context alive, rather than let the device reach reused memory.
      return DMA_ERROR_INTERNAL;
    }
    return result;
  }

  bool candidate_window = false;
  for (size_t i = 0; i < ctx->range_count; ++i) {
    const struct dma_range* range = &ctx->ranges[i];
    if (range->device_start > ctx->address_mask ||
        range->device_start % alignment != range->phys_start % alignment) {
      continue;
    }
    size_t usable = range->size;
    dma_addr_t remaining = ctx->address_mask - range->device_start;
    if (usable - 1 > remaining) {
      usable = (size_t)(remaining + 1);
    }
    if (frame_bytes > usable) {
      continue;
    }
    candidate_window = true;

    uintptr_t phys;
    if (pmm_alloc_in_range(frames, range->phys_start,
                           range->phys_start + usable, phys_alignment,
                           &phys) != PMM_OK) {
      continue;
    }
    dma_addr_t addr;
    if (!direct_address(ctx, phys, frame_bytes, &addr)) {
      pmm_free(phys, frames);
      continue;
    }
    buffer->ctx = ctx;
    buffer->cpu_addr = (void*)arch_phys_to_virt(phys);
    buffer->device_addr = addr;
    buffer->phys = phys;
    memory_set(buffer->cpu_addr, 0, frame_bytes);
    ctx_add_object(ctx);
    *out = buffer;
    return DMA_OK;
  }
  kmem_cache_free(&buffer_cache, buffer);
  return candidate_window ? DMA_ERROR_NO_MEMORY : DMA_ERROR_NOT_ADDRESSABLE;
}

enum dma_result dma_free_coherent(struct dma_buffer* buffer) {
  if (buffer == NULL) {
    return DMA_ERROR_INVALID_INPUT;
  }
  struct dma_ctx* ctx = buffer->ctx;
  // The device must lose access before the frames can be reused.
  if (ctx->domain != NULL) {
    enum dma_result result = unmap_iova(ctx, &buffer->iova);
    if (result != DMA_OK) {
      return result;
    }
  }
  if (pmm_free(buffer->phys, buffer->frames) != PMM_OK) {
    return DMA_ERROR_INTERNAL;
  }
  if (ctx->domain != NULL) {
    ctx_release_iova(ctx, &buffer->iova);
  }
  if (kmem_cache_free(&buffer_cache, buffer) != 0) {
    return DMA_ERROR_INTERNAL;
  }
  ctx_remove_object(ctx);
  return DMA_OK;
}

void* dma_buffer_cpu_addr(const struct dma_buffer* buffer) {
  return buffer != NULL ? buffer->cpu_addr : NULL;
}

dma_addr_t dma_buffer_device_addr(const struct dma_buffer* buffer) {
  return buffer != NULL ? buffer->device_addr : 0;
}

size_t dma_buffer_size(const struct dma_buffer* buffer) {
  return buffer != NULL ? buffer->size : 0;
}

uintptr_t dma_buffer_phys_addr(const struct dma_buffer* buffer) {
  return buffer != NULL ? buffer->phys : 0;
}

size_t dma_buffer_allocation_size(const struct dma_buffer* buffer) {
  return buffer != NULL ? buffer->frames * PMM_FRAME_SIZE : 0;
}

static bool memory_contiguous(const struct dma_memory* memory,
                              uintptr_t* out_phys) {
  uintptr_t virt = (uintptr_t)memory->cpu_addr;
  if (memory->size > UINTPTR_MAX - virt) {
    return false;
  }
  struct vmm_space* space = vmm_get_kernel_space();
  uintptr_t phys;
  if (vmm_translate(space, virt, &phys) != VMM_OK ||
      memory->size - 1 > UINTPTR_MAX - phys) {
    return false;
  }
  size_t first_chunk = PMM_FRAME_SIZE - (virt % PMM_FRAME_SIZE);
  size_t done = first_chunk < memory->size ? first_chunk : memory->size;
  while (done < memory->size) {
    uintptr_t next_phys;
    if (vmm_translate(space, virt + done, &next_phys) != VMM_OK ||
        next_phys != phys + done) {
      return false;
    }
    size_t chunk = memory->size - done;
    done += chunk < PMM_FRAME_SIZE ? chunk : PMM_FRAME_SIZE;
  }
  *out_phys = phys;
  return true;
}

// Map each physically contiguous run into the mapping's IOVA range.
static enum dma_result map_pages(struct dma_ctx* ctx, uintptr_t virt,
                                 const struct iova_range* range,
                                 unsigned permissions) {
  struct vmm_space* space = vmm_get_kernel_space();
  size_t size = (size_t)(range->last - range->start) + 1;
  size_t done = 0;
  while (done < size) {
    uintptr_t phys;
    if (vmm_translate(space, virt + done, &phys) != VMM_OK) {
      return DMA_ERROR_NOT_ADDRESSABLE;
    }
    size_t run = PMM_FRAME_SIZE;
    uintptr_t next;
    while (run < size - done &&
           vmm_translate(space, virt + done + run, &next) == VMM_OK &&
           next == phys + run) {
      run += PMM_FRAME_SIZE;
    }
    enum iommu_result result =
        iommu_map(ctx->domain, range->start + done, phys, run, permissions);
    if (result != IOMMU_OK) {
      return from_iommu_result(result);
    }
    done += run;
  }
  return DMA_OK;
}

static unsigned direction_permissions(enum dma_direction direction) {
  return (direction != DMA_FROM_DEVICE ? IOMMU_READ : 0) |
         (direction != DMA_TO_DEVICE ? IOMMU_WRITE : 0);
}

static bool direction_valid(enum dma_direction direction) {
  return direction == DMA_TO_DEVICE || direction == DMA_FROM_DEVICE ||
         direction == DMA_BIDIRECTIONAL;
}

// Reserve device addresses for memory starting at an offset into a page.
static enum dma_result create_iommu_mapping(struct memory_budget* budget,
                                            struct dma_ctx* ctx, size_t offset,
                                            size_t size,
                                            struct dma_mapping** out) {
  struct dma_mapping* mapping = budget_zalloc(budget, &mapping_cache);
  if (mapping == NULL) {
    return DMA_ERROR_NO_MEMORY;
  }
  enum dma_result result =
      ctx_alloc_iova(ctx, align_up(offset + size, PMM_FRAME_SIZE),
                     PMM_FRAME_SIZE, &mapping->iova);
  if (result != DMA_OK) {
    budget_free(budget, &mapping_cache, mapping);
    return result;
  }
  mapping->budget = budget;
  mapping->ctx = ctx;
  mapping->device_addr = mapping->iova.start + offset;
  mapping->size = size;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  *out = mapping;
  return DMA_OK;
}

// Undo a mapping whose pages could not all be mapped. If that fails too, it is
// leaked so that its device addresses stay unused.
static enum dma_result abandon_mapping(struct dma_mapping* mapping,
                                       enum dma_result result) {
  return dma_unmap(mapping) == DMA_OK ? result : DMA_ERROR_INTERNAL;
}

static enum dma_result map_iommu(struct dma_ctx* ctx,
                                 const struct dma_memory* memory,
                                 enum dma_direction direction,
                                 struct dma_mapping** out) {
  uintptr_t virt = (uintptr_t)memory->cpu_addr;
  size_t offset = virt % PMM_FRAME_SIZE;
  if (memory->size - 1 > UINTPTR_MAX - virt ||
      memory->size > SIZE_MAX - offset - (PMM_FRAME_SIZE - 1)) {
    return DMA_ERROR_NOT_ADDRESSABLE;
  }
  struct dma_mapping* mapping;
  enum dma_result result =
      create_iommu_mapping(NULL, ctx, offset, memory->size, &mapping);
  if (result != DMA_OK) {
    return result;
  }
  result = map_pages(ctx, virt - offset, &mapping->iova,
                     direction_permissions(direction));
  if (result != DMA_OK) {
    return abandon_mapping(mapping, result);
  }
  *out = mapping;
  return DMA_OK;
}

static enum dma_result map_direct(struct memory_budget* budget,
                                  struct dma_ctx* ctx, uintptr_t phys,
                                  size_t size, struct dma_mapping** out) {
  dma_addr_t addr;
  if (!direct_address(ctx, phys, size, &addr)) {
    return DMA_ERROR_NOT_ADDRESSABLE;
  }
  struct dma_mapping* mapping = budget_zalloc(budget, &mapping_cache);
  if (mapping == NULL) {
    return DMA_ERROR_NO_MEMORY;
  }
  mapping->budget = budget;
  mapping->ctx = ctx;
  mapping->device_addr = addr;
  mapping->size = size;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  ctx_add_object(ctx);
  *out = mapping;
  return DMA_OK;
}

enum dma_result dma_map(struct dma_ctx* ctx, const struct dma_memory* memory,
                        enum dma_direction direction,
                        struct dma_mapping** out) {
  if (ctx == NULL || memory == NULL || memory->cpu_addr == NULL ||
      memory->size == 0 || out == NULL || !direction_valid(direction)) {
    return DMA_ERROR_INVALID_INPUT;
  }
  *out = NULL;
  if (!ctx->coherent) {
    return DMA_ERROR_UNSUPPORTED;
  }
  if (ctx->domain != NULL) {
    return map_iommu(ctx, memory, direction, out);
  }
  uintptr_t phys;
  if (!memory_contiguous(memory, &phys)) {
    return DMA_ERROR_NOT_ADDRESSABLE;
  }
  return map_direct(NULL, ctx, phys, memory->size, out);
}

enum dma_result dma_map_frame(struct memory_budget* budget, struct dma_ctx* ctx,
                              const struct frame_view* view,
                              enum dma_direction direction,
                              struct dma_mapping** out) {
  if (ctx == NULL || view == NULL || view->size == 0 || out == NULL ||
      !direction_valid(direction)) {
    return DMA_ERROR_INVALID_INPUT;
  }
  *out = NULL;
  if (!ctx->coherent) {
    return DMA_ERROR_UNSUPPORTED;
  }
  struct frame_cursor cursor =
      frame_range(view->frame, view->offset, view->size);
  phys_addr_t phys;
  size_t part;
  if (ctx->domain == NULL) {
    part = frame_next(&cursor, &phys);
    return part == view->size ? map_direct(budget, ctx, phys, part, out)
                              : DMA_ERROR_NOT_ADDRESSABLE;
  }

  struct dma_mapping* mapping;
  enum dma_result result =
      create_iommu_mapping(budget, ctx, 0, view->size, &mapping);
  if (result != DMA_OK) {
    return result;
  }
  dma_addr_t at = mapping->iova.start;
  while ((part = frame_next(&cursor, &phys)) != 0) {
    enum iommu_result mapped = iommu_map(ctx->domain, at, phys, part,
                                         direction_permissions(direction));
    if (mapped != IOMMU_OK) {
      return abandon_mapping(mapping, from_iommu_result(mapped));
    }
    at += part;
  }
  *out = mapping;
  return DMA_OK;
}

enum dma_result dma_unmap(struct dma_mapping* mapping) {
  if (mapping == NULL) {
    return DMA_ERROR_INVALID_INPUT;
  }
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  struct dma_ctx* ctx = mapping->ctx;
  if (ctx->domain != NULL) {
    enum dma_result result = unmap_iova(ctx, &mapping->iova);
    if (result != DMA_OK) {
      return result;
    }
    ctx_release_iova(ctx, &mapping->iova);
  }
  if (budget_free(mapping->budget, &mapping_cache, mapping) != 0) {
    return DMA_ERROR_INTERNAL;
  }
  ctx_remove_object(ctx);
  return DMA_OK;
}

dma_addr_t dma_mapping_device_addr(const struct dma_mapping* mapping) {
  return mapping != NULL ? mapping->device_addr : 0;
}

size_t dma_mapping_size(const struct dma_mapping* mapping) {
  return mapping != NULL ? mapping->size : 0;
}

enum dma_result dma_sync_for_device(struct dma_mapping* mapping) {
  if (mapping == NULL) {
    return DMA_ERROR_INVALID_INPUT;
  }
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return DMA_OK;
}

enum dma_result dma_sync_for_cpu(struct dma_mapping* mapping) {
  if (mapping == NULL) {
    return DMA_ERROR_INVALID_INPUT;
  }
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return DMA_OK;
}
