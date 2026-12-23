#include <memory/frame.h>

#include <arch/memory/layout.h>
#include <common/memory.h>
#include <common/syscall.h>
#include <memory/budget.h>
#include <memory/pmm.h>

// Physically contiguous pages.
struct frame_run {
  phys_addr_t phys;
  size_t count;  // In frames.
  struct frame_run* next;
};

static struct budget_cache frame_cache;
static struct budget_cache run_cache;

int init_frames(void) {
  int result = budget_cache_init(&frame_cache, sizeof(struct frame_object));
  if (result != 0) {
    return result;
  }
  return budget_cache_init(&run_cache, sizeof(struct frame_run));
}

static void free_frame(struct frame_object* frame) {
  struct memory_budget* budget = frame->budget;
  size_t size = frame_size(frame);
  while (frame->runs != NULL) {
    struct frame_run* run = frame->runs;
    frame->runs = run->next;
    pmm_free(run->phys, run->count);
    budget_free(budget, &run_cache, run);
  }
  budget_free(budget, &frame_cache, frame);
  memory_budget_uncharge(budget, size);
}

// Allocate the largest runs available, up to the remaining size.
static bool allocate_runs(struct frame_object* frame) {
  struct frame_run** link = &frame->runs;
  size_t left = frame->count;
  size_t chunk = left;
  while (left != 0) {
    struct frame_run* run = budget_zalloc(frame->budget, &run_cache);
    if (run == NULL) {
      return false;
    }
    chunk = chunk < left ? chunk : left;
    while (chunk != 0 && pmm_alloc(chunk, &run->phys) != PMM_OK) {
      chunk /= 2;
    }
    if (chunk == 0) {
      budget_free(frame->budget, &run_cache, run);
      return false;
    }
    run->count = chunk;
    *link = run;
    link = &run->next;
    left -= chunk;
  }
  return true;
}

struct frame_object* frame_create(struct memory_budget* budget, size_t count) {
  // Capabilities store positions as 32-bit frame numbers. Reject what cannot fit
  // before taking memory which others may need meanwhile.
  if (count == 0 || count > UINT32_MAX || count > pmm_free_count()) {
    return NULL;
  }
  // Likewise, charge for all of the pages before taking any.
  if (!memory_budget_charge(budget, count * PMM_FRAME_SIZE)) {
    return NULL;
  }
  struct frame_object* frame = budget_zalloc(budget, &frame_cache);
  if (frame == NULL) {
    memory_budget_uncharge(budget, count * PMM_FRAME_SIZE);
    return NULL;
  }
  frame->references = 1;
  frame->budget = budget;
  frame->count = count;
  if (!allocate_runs(frame)) {
    free_frame(frame);
    return NULL;
  }
  for (struct frame_run* run = frame->runs; run != NULL; run = run->next) {
    memory_set((void*)arch_phys_to_virt(run->phys), 0,
               run->count * PMM_FRAME_SIZE);
  }
  return frame;
}

void frame_retain(struct frame_object* frame) {
  __atomic_fetch_add(&frame->references, 1, __ATOMIC_RELAXED);
}

void frame_release(struct frame_object* frame) {
  if (__atomic_sub_fetch(&frame->references, 1, __ATOMIC_ACQ_REL) == 0) {
    free_frame(frame);
  }
}

size_t frame_size(const struct frame_object* frame) {
  return frame->count * PMM_FRAME_SIZE;
}

void frame_write(struct frame_object* frame, size_t offset, const void* data,
                 size_t size) {
  struct frame_cursor cursor = frame_range(frame, offset, size);
  const uint8_t* from = data;
  phys_addr_t phys;
  size_t part;
  while ((part = frame_next(&cursor, &phys)) != 0) {
    memory_copy((void*)arch_phys_to_virt(phys), from, part);
    from += part;
  }
}

struct frame_cursor frame_range(const struct frame_object* frame, size_t offset,
                                size_t size) {
  const struct frame_run* run = frame->runs;
  while (run != NULL && offset >= run->count * PMM_FRAME_SIZE) {
    offset -= run->count * PMM_FRAME_SIZE;
    run = run->next;
  }
  return (struct frame_cursor){.run = run, .offset = offset, .left = size};
}

size_t frame_next(struct frame_cursor* cursor, phys_addr_t* phys) {
  if (cursor->left == 0 || cursor->run == NULL) {
    return 0;
  }
  size_t part = cursor->run->count * PMM_FRAME_SIZE - cursor->offset;
  part = part < cursor->left ? part : cursor->left;
  *phys = cursor->run->phys + cursor->offset;
  cursor->run = cursor->run->next;
  cursor->offset = 0;
  cursor->left -= part;
  return part;
}

struct capability frame_view_to_cap(struct frame_view view, uint8_t rights) {
  return (struct capability){
      .type = CAP_TYPE_FRAME,
      .rights = rights,
      .badge = ((uint64_t)(view.offset / PMM_FRAME_SIZE) << 32) |
               (view.size / PMM_FRAME_SIZE),
      .object = view.frame,
  };
}

struct frame_view frame_view_from_cap(const struct capability* cap) {
  return (struct frame_view){
      .frame = cap->object,
      .offset = (size_t)(cap->badge >> 32) * PMM_FRAME_SIZE,
      .size = (size_t)(cap->badge & UINT32_MAX) * PMM_FRAME_SIZE,
  };
}

bool frame_view_slice(struct frame_view view, size_t offset, size_t size,
                      struct frame_view* out) {
  if (offset >= view.size) {
    return false;
  }
  if (size == MAP_TO_END) {
    size = view.size - offset;
  }
  if (size == 0 || (offset | size) % PMM_FRAME_SIZE != 0 ||
      size > view.size - offset) {
    return false;
  }
  *out = (struct frame_view){
      .frame = view.frame, .offset = view.offset + offset, .size = size};
  return true;
}
