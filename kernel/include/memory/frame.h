#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <arch/memory/paging.h>
#include <proc/capabilities.h>

struct frame_run;
struct memory_budget;

// Memory shared by processes and devices. Capabilities and mappings each hold a
// reference, and the last one to go frees all of it, even if they only covered
// part. The pages need not be physically contiguous.
struct frame_object {
  size_t references;
  struct memory_budget* budget;  // Of whoever created it.
  size_t count;                  // In frames.
  struct frame_run* runs;
};

int init_frames(void);

// Allocate zeroed memory, charged to the budget until it is freed. The caller owns
// one reference. Returns NULL if there is not enough.
struct frame_object* frame_create(struct memory_budget* budget, size_t count);
void frame_retain(struct frame_object* frame);
// The caller must have removed the mapping, if any, which the reference was for.
void frame_release(struct frame_object* frame);
size_t frame_size(const struct frame_object* frame);
// Fill part of a frame object from kernel memory. The range must be inside it.
void frame_write(struct frame_object* frame, size_t offset, const void* data,
                 size_t size);

// Walks the physically contiguous parts of a range inside a frame object.
struct frame_cursor {
  const struct frame_run* run;
  size_t offset;  // Within the run.
  size_t left;
};

struct frame_cursor frame_range(const struct frame_object* frame, size_t offset,
                                size_t size);
// Get the next part. Returns its size, or zero at the end.
size_t frame_next(struct frame_cursor* cursor, phys_addr_t* phys);

// The part of a frame object which a capability gives access to, in bytes.
struct frame_view {
  struct frame_object* frame;
  size_t offset;
  size_t size;
};

// A capability stores the whole view, so slicing one needs no allocation. This
// does not take a reference.
struct capability frame_view_to_cap(struct frame_view view, uint8_t rights);
struct frame_view frame_view_from_cap(const struct capability* cap);
// Take a page-aligned part of a view. Fails if it is not entirely inside. A size
// of MAP_TO_END takes everything after the offset.
bool frame_view_slice(struct frame_view view, size_t offset, size_t size,
                      struct frame_view* out);
