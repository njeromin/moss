#pragma once

#include <memory/frame.h>
#include <dma/dma.h>

// Part of a frame object mapped for a device. Keeps both the memory and the DMA context
// alive, so the memory cannot be reused while the device can reach it.
struct dma_frame;

int init_dma_frames(void);

// The caller owns one reference to the new mapping. Its records are charged to the
// budget, but not the memory.
enum dma_result dma_frame_map(struct memory_budget* budget, struct dma_ctx* ctx,
                              struct frame_view view,
                              enum dma_direction direction,
                              struct dma_frame** out);
void dma_frame_retain(struct dma_frame* mapping);
// The device loses access with the last reference. If the IOMMU fails to remove
// it, the memory is leaked, as the device may still be able to reach it.
void dma_frame_release(struct dma_frame* mapping);
dma_addr_t dma_frame_device_addr(const struct dma_frame* mapping);
