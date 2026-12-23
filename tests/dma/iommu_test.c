/* Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Ikernel/include -Icommon/include \
 -Itests/dma/include tests/dma/iommu_test.c kernel/dma/dma.c \
 kernel/dma/iova.c kernel/dma/frame.c kernel/iommu/iommu.c \
 kernel/memory/frame.c kernel/memory/pmm.c kernel/memory/budget.c kernel/memory/kmem_cache.c kernel/memory/kmem_slab.c \
 common/memory.c -o /tmp/dma_iommu_test && /tmp/dma_iommu_test
 */
#include <assert.h>
#include <string.h>
#include <dma/config.h>
#include <dma/dma.h>
#include <dma/frame.h>
#include "host_stubs.h"

void console_log(const char* subject, const char* format, ...) {
  (void)subject;
  (void)format;
}

#define FAKE_PAGES 32
#define DEVICE_ID 7

// One domain whose page table covers IOVA pages 0..FAKE_PAGES-1.
static struct {
  struct iommu_domain domain;
  bool domain_live;
  bool attached;
  uintptr_t phys[FAKE_PAGES];
  unsigned permissions[FAKE_PAGES];
  size_t map_calls;
  // Fail after mapping this many more pages; negative disables it.
  int map_budget;
  bool fail_unmap;
  bool fail_attach;
  bool fail_detach;
} fake = {.map_budget = -1};

static enum iommu_result fake_domain_create(struct iommu* iommu,
                                            struct memory_budget* budget,
                                            struct iommu_domain** out) {
  (void)budget;
  (void)iommu;
  assert(!fake.domain_live);
  fake.domain_live = true;
  *out = &fake.domain;
  return IOMMU_OK;
}

static void fake_domain_destroy(struct iommu_domain* domain) {
  assert(domain == &fake.domain && fake.domain_live && !fake.attached);
  for (size_t i = 0; i < FAKE_PAGES; ++i) {
    assert(fake.permissions[i] == 0);
  }
  fake.domain_live = false;
}

static enum iommu_result fake_attach(struct iommu_domain* domain, uint32_t id) {
  assert(domain == &fake.domain && id == DEVICE_ID && !fake.attached);
  if (fake.fail_attach) {
    return IOMMU_ERROR_BUSY;
  }
  fake.attached = true;
  return IOMMU_OK;
}

static enum iommu_result fake_detach(struct iommu_domain* domain, uint32_t id) {
  assert(domain == &fake.domain && id == DEVICE_ID && fake.attached);
  if (fake.fail_detach) {
    return IOMMU_ERROR_INTERNAL;
  }
  fake.attached = false;
  return IOMMU_OK;
}

static enum iommu_result fake_map(struct iommu_domain* domain, uint64_t iova,
                                  phys_addr_t phys, size_t size,
                                  unsigned permissions) {
  assert(domain == &fake.domain);
  ++fake.map_calls;
  for (size_t done = 0; done < size; done += 4096) {
    if (fake.map_budget == 0) {
      return IOMMU_ERROR_NO_MEMORY;
    }
    if (fake.map_budget > 0) {
      --fake.map_budget;
    }
    size_t page = (iova + done) / 4096;
    assert(page < FAKE_PAGES && fake.permissions[page] == 0);
    fake.phys[page] = phys + done;
    fake.permissions[page] = permissions;
  }
  return IOMMU_OK;
}

static enum iommu_result fake_unmap(struct iommu_domain* domain, uint64_t iova,
                                    size_t size) {
  assert(domain == &fake.domain);
  if (fake.fail_unmap) {
    return IOMMU_ERROR_INTERNAL;
  }
  for (size_t done = 0; done < size; done += 4096) {
    fake.permissions[(iova + done) / 4096] = 0;
  }
  return IOMMU_OK;
}

static const struct iommu_ops fake_ops = {
    .domain_create = fake_domain_create,
    .domain_destroy = fake_domain_destroy,
    .attach = fake_attach,
    .detach = fake_detach,
    .map = fake_map,
    .unmap = fake_unmap,
};

static size_t mapped_pages(void) {
  size_t count = 0;
  for (size_t i = 0; i < FAKE_PAGES; ++i) {
    count += fake.permissions[i] != 0;
  }
  return count;
}

// Count free frames, checking that none of them is reachable by the device.
static size_t free_frames(void) {
  static uintptr_t frames[64];
  size_t count = 0;
  while (count < 64 && pmm_alloc(1, &frames[count]) == PMM_OK) {
    for (size_t i = 0; i < FAKE_PAGES; ++i) {
      assert(fake.permissions[i] == 0 || fake.phys[i] != frames[count]);
    }
    ++count;
  }
  for (size_t i = 0; i < count; ++i) {
    assert(pmm_free(frames[i], 1) == PMM_OK);
  }
  return count;
}

static bool is_free(uintptr_t phys) {
  uintptr_t out;
  if (pmm_alloc_in_range(1, phys, phys + 4096, 4096, &out) != PMM_OK) {
    return false;
  }
  assert(pmm_free(out, 1) == PMM_OK);
  return true;
}

static struct frame_view whole(struct frame_object* frame) {
  return (struct frame_view){.frame = frame, .size = frame_size(frame)};
}

static uintptr_t page_phys(const struct frame_object* frame, size_t page) {
  struct frame_cursor cursor = frame_range(frame, page * 4096, 4096);
  uintptr_t phys;
  assert(frame_next(&cursor, &phys) == 4096);
  return phys;
}

// The device sees one range even if the pages are scattered.
static void test_scattered(struct dma_device_config* config) {
  static uintptr_t filler[64];
  size_t count = 0;
  while (count < 64 && pmm_alloc(1, &filler[count]) == PMM_OK) {
    ++count;
  }
  for (size_t i = 0; i < count; ++i) {
    if (filler[i] / 4096 % 2 == 0) {
      assert(pmm_free(filler[i], 1) == PMM_OK);
    }
  }
  struct dma_ctx* ctx;
  struct dma_frame* mapping;
  assert(dma_ctx_create(config, &ctx) == DMA_OK);
  struct frame_object* frame = frame_create(NULL, 5);
  assert(page_phys(frame, 1) != page_phys(frame, 0) + 4096);
  const struct frame_view middle = {
      .frame = frame, .offset = 4096, .size = 3 * 4096};
  assert(dma_frame_map(NULL, ctx, middle, DMA_FROM_DEVICE, &mapping) == DMA_OK);
  size_t first = dma_frame_device_addr(mapping) / 4096;
  assert(mapped_pages() == 3);
  for (size_t i = 0; i < 3; ++i) {
    assert(fake.phys[first + i] == page_phys(frame, i + 1) &&
           fake.permissions[first + i] == IOMMU_WRITE);
  }
  dma_frame_release(mapping);
  assert(mapped_pages() == 0);

  // Failing between two parts undoes the first.
  fake.map_budget = 2;
  assert(dma_frame_map(NULL, ctx, middle, DMA_TO_DEVICE, &mapping) ==
         DMA_ERROR_NO_MEMORY);
  assert(mapped_pages() == 0 && frame->references == 1);
  // If that is not possible, the memory is leaked.
  fake.map_budget = 2;
  fake.fail_unmap = true;
  assert(dma_frame_map(NULL, ctx, middle, DMA_TO_DEVICE, &mapping) ==
         DMA_ERROR_INTERNAL);
  fake.map_budget = -1;
  fake.fail_unmap = false;
  assert(mapped_pages() == 2 && frame->references == 2);
  memset(fake.permissions, 0, sizeof(fake.permissions));
  fake.domain_live = false;
  fake.attached = false;

  // A direct context has nothing to make scattered pages look like one range.
  const struct dma_range range = {
      .phys_start = 0, .device_start = 0, .size = UINTPTR_MAX};
  const struct dma_device_config direct = {
      .address_mask = UINT64_MAX,
      .coherent = true,
      .ranges = &range,
      .range_count = 1,
  };
  assert(dma_ctx_create(&direct, &ctx) == DMA_OK);
  assert(dma_frame_map(NULL, ctx, middle, DMA_TO_DEVICE, &mapping) ==
         DMA_ERROR_NOT_ADDRESSABLE);
  const struct frame_view last = {
      .frame = frame, .offset = 4 * 4096, .size = 4096};
  assert(dma_frame_map(NULL, ctx, last, DMA_TO_DEVICE, &mapping) == DMA_OK);
  assert(dma_frame_device_addr(mapping) == page_phys(frame, 4));
  dma_frame_release(mapping);
  dma_ctx_release(ctx);
  frame_release(frame);
  frame_release(frame);
  for (size_t i = 0; i < count; ++i) {
    if (filler[i] / 4096 % 2 != 0) {
      assert(pmm_free(filler[i], 1) == PMM_OK);
    }
  }
}

int main(void) {
  assert(pmm_init() == PMM_OK);
  struct iommu iommu = {
      .ops = &fake_ops, .page_size = 4096, .iova_last = FAKE_PAGES * 4096 - 1};
  struct iommu_endpoint endpoint = {.iommu = &iommu, .id = DEVICE_ID};
  // Unsorted and overlapping: together they exclude IOVA pages 4..7.
  struct dma_reserved_range reserved[] = {{.start = 0x6000, .size = 0x2000},
                                          {.start = 0x4000, .size = 0x2800}};
  struct dma_device_config config = {.address_mask = UINT64_MAX >> 1,
                                     .coherent = true,
                                     .iommu = &endpoint,
                                     .reserved = reserved,
                                     .reserved_count = 2};
  struct dma_ctx* ctx;
  struct dma_buffer* buffer;
  struct dma_buffer* second;
  struct dma_mapping* mapping;

  // An unusable IOMMU must not fall back to direct DMA.
  struct dma_range window = {
      .phys_start = (uintptr_t)ram, .device_start = 0, .size = sizeof(ram)};
  config.ranges = &window;
  config.range_count = 1;
  endpoint.iommu = NULL;
  assert(dma_ctx_create(&config, &ctx) == DMA_ERROR_UNSUPPORTED);
  endpoint.iommu = &iommu;
  fake.fail_attach = true;
  assert(dma_ctx_create(&config, &ctx) == DMA_ERROR_BUSY);
  assert(!fake.domain_live);
  fake.fail_attach = false;

  // Coherent buffers are zeroed, aligned, and avoid zero and reserved ranges.
  assert(dma_ctx_create(&config, &ctx) == DMA_OK);
  assert(fake.attached);
  assert(dma_alloc_coherent(ctx, 6000, 64, &buffer) == DMA_OK);
  assert(dma_buffer_device_addr(buffer) == 0x1000);
  assert(fake.phys[1] == dma_buffer_phys_addr(buffer));
  assert(fake.phys[2] == dma_buffer_phys_addr(buffer) + 4096);
  assert(fake.permissions[1] == (IOMMU_READ | IOMMU_WRITE));
  assert(dma_alloc_coherent(ctx, 8192, 8192, &second) == DMA_OK);
  assert(dma_buffer_device_addr(second) == 0x8000);
  assert((dma_buffer_phys_addr(second) & 8191) == 0);
  assert(dma_ctx_destroy(ctx) == DMA_ERROR_BUSY);
  size_t before = free_frames();
  ((unsigned char*)dma_buffer_cpu_addr(buffer))[5] = 0xa5;
  assert(dma_free_coherent(buffer) == DMA_OK);
  assert(free_frames() == before + 2);
  assert(dma_alloc_coherent(ctx, 6000, 64, &buffer) == DMA_OK);
  assert(dma_buffer_device_addr(buffer) == 0x1000);  // The IOVA is reused.
  for (size_t i = 0; i < 8192; ++i) {
    assert(((unsigned char*)dma_buffer_cpu_addr(buffer))[i] == 0);
  }
  assert(dma_free_coherent(buffer) == DMA_OK);
  assert(dma_free_coherent(second) == DMA_OK);
  assert(mapped_pages() == 0);

  // Existing memory keeps its page offset; discontiguous pages join in IOVA.
  uintptr_t phys;
  assert(pmm_alloc(4, &phys) == PMM_OK);
  struct dma_memory memory = {.cpu_addr = (void*)(phys + 100), .size = 8192};
  gap_page = phys + 4096;
  fake.map_calls = 0;
  assert(dma_map(ctx, &memory, DMA_TO_DEVICE, &mapping) == DMA_OK);
  assert(dma_mapping_device_addr(mapping) == 0x1000 + 100);
  assert(dma_mapping_size(mapping) == 8192);
  assert(fake.map_calls == 2 && mapped_pages() == 3);
  assert(fake.phys[1] == phys && fake.phys[2] == phys + 8192 &&
         fake.phys[3] == phys + 12288);
  assert(fake.permissions[1] == IOMMU_READ);
  assert(dma_unmap(mapping) == DMA_OK);
  gap_page = 0;
  assert(dma_map(ctx, &memory, DMA_FROM_DEVICE, &mapping) == DMA_OK);
  assert(fake.permissions[1] == IOMMU_WRITE);
  assert(dma_unmap(mapping) == DMA_OK);
  assert(mapped_pages() == 0);

  // Failures part-way through, including untranslatable memory, roll back.
  before = free_frames();
  fake.map_budget = 1;
  assert(dma_map(ctx, &memory, DMA_TO_DEVICE, &mapping) == DMA_ERROR_NO_MEMORY);
  fake.map_budget = 1;
  assert(dma_alloc_coherent(ctx, 8192, 1, &buffer) == DMA_ERROR_NO_MEMORY);
  fake.map_budget = -1;
  memory.cpu_addr = ram + sizeof(ram) - 4096;
  assert(dma_map(ctx, &memory, DMA_TO_DEVICE, &mapping) ==
         DMA_ERROR_NOT_ADDRESSABLE);
  assert(mapped_pages() == 0 && free_frames() == before);

  // Exhausted IOVA space is distinct from a request which can never fit.
  assert(dma_alloc_coherent(ctx, 25 * 4096, 1, &buffer) == DMA_ERROR_NO_MEMORY);
  assert(dma_alloc_coherent(ctx, 32 * 4096, 1, &buffer) ==
         DMA_ERROR_NOT_ADDRESSABLE);
  assert(dma_alloc_coherent(ctx, 24 * 4096, 1, &buffer) == DMA_OK);
  assert(dma_buffer_device_addr(buffer) == 0x8000);

  // Frames stay allocated until the device has lost access; free is retryable.
  before = free_frames();
  fake.fail_unmap = true;
  assert(dma_free_coherent(buffer) == DMA_ERROR_INTERNAL);
  assert(free_frames() == before);
  assert(dma_ctx_destroy(ctx) == DMA_ERROR_BUSY);
  fake.fail_unmap = false;
  assert(dma_free_coherent(buffer) == DMA_OK);
  assert(free_frames() == before + 24);

  // The context survives a failed detach.
  fake.fail_detach = true;
  assert(dma_ctx_destroy(ctx) == DMA_ERROR_INTERNAL);
  fake.fail_detach = false;
  assert(dma_ctx_destroy(ctx) == DMA_OK);
  assert(!fake.domain_live && !fake.attached);

  // A shared context lasts until its last reference and buffer have gone.
  assert(dma_ctx_create(&config, &ctx) == DMA_OK);
  dma_ctx_retain(ctx);
  assert(dma_ctx_destroy(ctx) == DMA_ERROR_BUSY);
  dma_ctx_release(ctx);
  assert(fake.domain_live && fake.attached);
  assert(dma_alloc_coherent(ctx, 1, 1, &buffer) == DMA_OK);
  assert(dma_alloc_coherent(ctx, 1, 1, &second) == DMA_OK);
  dma_ctx_release(ctx);
  assert(dma_free_coherent(buffer) == DMA_OK);
  assert(fake.domain_live && fake.attached);
  assert(dma_free_coherent(second) == DMA_OK);
  assert(!fake.domain_live && !fake.attached);
  assert(dma_ctx_create(&config, &ctx) == DMA_OK);
  dma_ctx_release(ctx);
  assert(!fake.domain_live && !fake.attached);

  // A device keeps the memory and the context it was given alive.
  assert(init_frames() == 0 && init_dma_frames() == 0);
  assert(dma_ctx_create(&config, &ctx) == DMA_OK);
  struct frame_object* frame = frame_create(NULL, 2);
  struct dma_frame* shared;
  phys = page_phys(frame, 0);
  assert(dma_frame_map(NULL, ctx, whole(frame), DMA_TO_DEVICE, &shared) ==
         DMA_OK);
  assert(fake.phys[1] == phys && fake.permissions[1] == IOMMU_READ);
  assert(dma_frame_device_addr(shared) == 0x1000 && mapped_pages() == 2);
  dma_ctx_release(ctx);
  frame_release(frame);
  dma_frame_retain(shared);
  dma_frame_release(shared);
  assert(!is_free(phys) && mapped_pages() == 2 && fake.attached);
  dma_frame_release(shared);
  assert(is_free(phys) && mapped_pages() == 0 && !fake.attached);

  // It is not reused if the device may still be able to reach it.
  assert(dma_ctx_create(&config, &ctx) == DMA_OK);
  frame = frame_create(NULL, 2);
  fake.map_budget = 1;
  assert(dma_frame_map(NULL, ctx, whole(frame), DMA_BIDIRECTIONAL, &shared) ==
         DMA_ERROR_NO_MEMORY);
  fake.map_budget = -1;
  assert(frame->references == 1 && mapped_pages() == 0);
  assert(dma_frame_map(NULL, ctx, whole(frame), DMA_BIDIRECTIONAL, &shared) ==
         DMA_OK);
  phys = page_phys(frame, 0);
  frame_release(frame);
  fake.fail_unmap = true;
  dma_frame_release(shared);
  fake.fail_unmap = false;
  assert(!is_free(phys) && frame->references == 1);
  // Tidy up the leak, so that the context can go.
  memset(fake.permissions, 0, sizeof(fake.permissions));
  fake.domain_live = false;
  fake.attached = false;

  test_scattered(&config);

  // The device's address mask limits allocation below the IOMMU's own limit.
  config.address_mask = 0x3fff;
  config.reserved_count = 0;
  assert(dma_ctx_create(&config, &ctx) == DMA_OK);
  assert(dma_alloc_coherent(ctx, 3 * 4096, 1, &buffer) == DMA_OK);
  assert(dma_alloc_coherent(ctx, 1, 1, &second) == DMA_ERROR_NO_MEMORY);
  assert(dma_free_coherent(buffer) == DMA_OK);
  assert(dma_alloc_coherent(ctx, 4 * 4096, 1, &buffer) ==
         DMA_ERROR_NOT_ADDRESSABLE);

  // A failed rollback leaks the buffer rather than exposing reused frames.
  before = free_frames();
  fake.map_budget = 1;
  fake.fail_unmap = true;
  assert(dma_alloc_coherent(ctx, 8192, 1, &buffer) == DMA_ERROR_INTERNAL);
  assert(free_frames() == before - 2);
  assert(dma_ctx_destroy(ctx) == DMA_ERROR_BUSY);
  return 0;
}
