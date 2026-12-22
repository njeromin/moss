#include <dma/frame.h>

#include <core/console.h>
#include <memory/kmem_cache.h>

#define _CONSOLE_LOG_SUBJECT "dma"

struct dma_frame {
  size_t references;
  struct dma_mapping* mapping;
  struct frame_object* frame;
};

static struct kmem_cache dma_frame_cache;

int init_dma_frames(void) {
  return kmem_cache_init(&dma_frame_cache, "dma_frame",
                         sizeof(struct dma_frame));
}

enum dma_result dma_frame_map(struct dma_ctx* ctx, struct frame_view view,
                              enum dma_direction direction,
                              struct dma_frame** out) {
  struct dma_frame* mapping = kmem_cache_zalloc(&dma_frame_cache);
  if (mapping == NULL) {
    return DMA_ERROR_NO_MEMORY;
  }
  frame_retain(view.frame);
  enum dma_result result =
      dma_map_frame(ctx, &view, direction, &mapping->mapping);
  if (result != DMA_OK) {
    // After an internal error the device may be able to reach the memory.
    if (result != DMA_ERROR_INTERNAL) {
      frame_release(view.frame);
    }
    kmem_cache_free(&dma_frame_cache, mapping);
    return result;
  }
  mapping->references = 1;
  mapping->frame = view.frame;
  *out = mapping;
  return DMA_OK;
}

void dma_frame_retain(struct dma_frame* mapping) {
  __atomic_fetch_add(&mapping->references, 1, __ATOMIC_RELAXED);
}

void dma_frame_release(struct dma_frame* mapping) {
  if (__atomic_sub_fetch(&mapping->references, 1, __ATOMIC_ACQ_REL) != 0) {
    return;
  }
  if (dma_unmap(mapping->mapping) == DMA_OK) {
    frame_release(mapping->frame);
  } else {
    console_log(_CONSOLE_LOG_SUBJECT,
                "Failed to unmap memory from a device. Leaking %zu bytes.\n",
                frame_size(mapping->frame));
  }
  kmem_cache_free(&dma_frame_cache, mapping);
}

dma_addr_t dma_frame_device_addr(const struct dma_frame* mapping) {
  return dma_mapping_device_addr(mapping->mapping);
}
