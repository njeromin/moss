/* Checks that memory is freed exactly when nothing refers to it any more. Run
 from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Itests/dma/include -Itests/dma \
 -Ikernel/include -Icommon/include tests/memory/user_space_test.c \
 kernel/memory/user_space.c kernel/memory/frame.c kernel/memory/pmm.c \
 kernel/memory/kmem_cache.c common/memory.c -o /tmp/user_space_test \
 && /tmp/user_space_test
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <common/syscall.h>
#include <memory/user_space.h>
#include "host_stubs.h"

#define PAGE 4096
#define PAGES 64
#define FRAMES 6
#define VADDR 0x10000

// The page table of the only space: physical addresses, or zero.
static uintptr_t table[PAGES];
// Fail after mapping this many more pages; negative disables it.
static int map_budget = -1;

enum vmm_status vmm_create_space(struct vmm_space* space) {
  space->root_phys = 1;
  return VMM_OK;
}

enum vmm_status vmm_destroy_space(struct vmm_space* space) {
  (void)space;
  memset(table, 0, sizeof(table));
  return VMM_OK;
}

enum vmm_status vmm_map(struct vmm_space* space, uintptr_t virt, uintptr_t phys,
                        size_t size, uint8_t flags) {
  (void)space;
  (void)flags;
  for (size_t done = 0; done < size; done += PAGE) {
    size_t page = (virt + done - VADDR) / PAGE;
    if (map_budget == 0) {
      return VMM_ERROR;
    }
    --map_budget;
    assert(page < PAGES && table[page] == 0);
    table[page] = phys + done;
  }
  return VMM_OK;
}

enum vmm_status vmm_unmap(struct vmm_space* space, uintptr_t virt,
                          size_t size) {
  (void)space;
  for (size_t done = 0; done < size; done += PAGE) {
    size_t page = (virt + done - VADDR) / PAGE;
    if (table[page] == 0) {
      return VMM_ERROR;
    }
    table[page] = 0;
  }
  return VMM_OK;
}

// Whether the allocator considers every page of the frame object free.
static bool is_free(uintptr_t phys) {
  uintptr_t out;
  if (pmm_alloc_in_range(1, phys, phys + PAGE, PAGE, &out) != PMM_OK) {
    return false;
  }
  assert(pmm_free(out, 1) == PMM_OK);
  return true;
}

static struct frame_view whole(struct frame_object* frame) {
  return (struct frame_view){.frame = frame, .size = frame_size(frame)};
}

static uintptr_t page_phys(const struct frame_object* frame, size_t page) {
  struct frame_cursor cursor = frame_range(frame, page * PAGE, PAGE);
  uintptr_t phys;
  assert(frame_next(&cursor, &phys) == PAGE);
  uintptr_t end;
  assert(frame_next(&cursor, &end) == 0);
  return phys;
}

// Leave only single free pages, so that every larger frame object is scattered.
static void fragment(void) {
  uintptr_t phys[PAGES];
  size_t count = 0;
  while (count < PAGES && pmm_alloc(1, &phys[count]) == PMM_OK) {
    ++count;
  }
  assert(pmm_free_count() == 0);
  size_t freed = 0;
  for (size_t i = 0; i < count; ++i) {
    if (phys[i] / PAGE % 2 == 0) {
      assert(pmm_free(phys[i], 1) == PMM_OK);
      ++freed;
    }
  }
  assert(pmm_free_count() == freed);
}

static void test_contents(bool scattered) {
  // Dirty the memory first, to check that it is cleared.
  struct frame_object* frame = frame_create(4);
  static unsigned char data[4 * PAGE];
  memset(data, 0xff, sizeof(data));
  frame_write(frame, 0, data, sizeof(data));
  frame_release(frame);
  frame = frame_create(4);
  size_t adjacent = 0;
  for (size_t i = 0; i < 4; ++i) {
    const unsigned char* page = (const unsigned char*)page_phys(frame, i);
    for (size_t j = 0; j < PAGE; ++j) {
      assert(page[j] == 0);
    }
    adjacent += i != 0 && page_phys(frame, i) == page_phys(frame, i - 1) + PAGE;
  }
  assert(adjacent == (scattered ? 0 : 3));

  for (size_t i = 0; i < sizeof(data); ++i) {
    data[i] = (unsigned char)(i * 7 + i / PAGE);
  }
  frame_write(frame, 100, data, 3 * PAGE);
  for (size_t i = 0; i < 4 * PAGE; ++i) {
    unsigned char expected = i >= 100 && i < 100 + 3 * PAGE ? data[i - 100] : 0;
    assert(((unsigned char*)page_phys(frame, i / PAGE))[i % PAGE] == expected);
  }
  frame_release(frame);
}

static void test_views(void) {
  struct frame_object* frame = frame_create(4);
  struct frame_view view;
  struct frame_view inner;
  assert(frame_view_slice(whole(frame), PAGE, MAP_TO_END, &view));
  assert(view.offset == PAGE && view.size == 3 * PAGE);
  assert(frame_view_slice(view, PAGE, PAGE, &inner));
  assert(inner.offset == 2 * PAGE && inner.size == PAGE);
  struct capability cap = frame_view_to_cap(inner, 3);
  inner = frame_view_from_cap(&cap);
  assert(cap.rights == 3 && inner.frame == frame && inner.offset == 2 * PAGE &&
         inner.size == PAGE);
  // Slices stay inside the view, not only inside the frame object.
  assert(!frame_view_slice(inner, 0, 2 * PAGE, &view));
  assert(!frame_view_slice(inner, PAGE, MAP_TO_END, &view));
  assert(!frame_view_slice(inner, 0, 0, &view));
  assert(!frame_view_slice(inner, 1, MAP_TO_END, &view));
  assert(!frame_view_slice(whole(frame), PAGE, PAGE + 1, &view));
  assert(!frame_view_slice(whole(frame), PAGE, (size_t)0 - PAGE, &view));
  assert(!frame_view_slice(whole(frame), (size_t)0 - PAGE, 2 * PAGE, &view));
  frame_release(frame);
}

static void test_mapping_failure(struct user_space* space) {
  // A failure part-way through leaves nothing mapped.
  struct frame_object* frame = frame_create(3);
  uintptr_t phys = page_phys(frame, 0);
  map_budget = 2;
  assert(user_space_map_frame(space, VADDR, whole(frame), 0) == SYS_ERR_NO_MEM);
  map_budget = -1;
  assert(table[0] == 0 && table[1] == 0 && frame->references == 1);
  // Ranges are not freed when they are unmapped.
  assert(user_space_map_range(space, VADDR, phys, PAGE, 0) == SYS_OK);
  assert(user_space_unmap(space, VADDR, PAGE) == SYS_OK && !is_free(phys));
  frame_release(frame);
  assert(is_free(phys));
}

// Compare random operations with a list of what should be mapped.
static void test_random(void) {
  struct user_space space;
  assert(user_space_create(&space) == VMM_OK);
  test_mapping_failure(&space);
  struct frame_object* frames[FRAMES] = {0};
  size_t counts[FRAMES] = {0};
  uintptr_t pages[FRAMES][4] = {0};
  size_t owner[PAGES] = {0};  // Index of the mapping plus one, or zero.
  uintptr_t expected[PAGES] = {0};
  size_t mapping_frame[PAGES + 1] = {0};
  bool held[FRAMES] = {0};
  size_t mapped[FRAMES] = {0};
  for (int round = 0; round < 50000; ++round) {
    size_t i = (size_t)rand() % FRAMES;
    size_t page = (size_t)rand() % PAGES;
    size_t count = 1 + (size_t)rand() % 8;
    int action = rand() % 4;
    if (action == 0 && !held[i] && mapped[i] == 0) {
      counts[i] = 1 + (size_t)rand() % 4;
      frames[i] = frame_create(counts[i]);
      assert(frames[i] != NULL);
      for (size_t p = 0; p < counts[i]; ++p) {
        pages[i][p] = page_phys(frames[i], p);
      }
      held[i] = true;
    } else if (action == 1 && held[i]) {
      held[i] = false;
      frame_release(frames[i]);
    } else if (action == 2 && held[i]) {
      size_t offset = (size_t)rand() % counts[i];
      count = 1 + (size_t)rand() % (counts[i] - offset);
      if (page + count > PAGES) {
        continue;
      }
      bool clear = true;
      for (size_t p = page; p < page + count; ++p) {
        clear = clear && owner[p] == 0;
      }
      struct frame_view view = {
          .frame = frames[i], .offset = offset * PAGE, .size = count * PAGE};
      int result = user_space_map_frame(&space, VADDR + page * PAGE, view, 0);
      assert(result == (clear ? SYS_OK : SYS_ERR_ALREADY_MAPPED));
      if (clear) {
        for (size_t p = 0; p < count; ++p) {
          owner[page + p] = page + 1;
          expected[page + p] = pages[i][offset + p];
        }
        mapping_frame[page + 1] = i;
        ++mapped[i];
      }
    } else if (action == 3 && page + count <= PAGES) {
      size_t end = page + count;
      bool complete =
          owner[page] == page + 1 &&
          (end == PAGES || owner[end] == 0 || owner[end] == end + 1);
      for (size_t p = page; p < end; ++p) {
        complete = complete && owner[p] != 0;
      }
      int result = user_space_unmap(&space, VADDR + page * PAGE, count * PAGE);
      assert(result == (complete ? SYS_OK : SYS_ERR_INVALID_ARG));
      for (size_t p = page; complete && p < end; ++p) {
        if (owner[p] == p + 1) {
          --mapped[mapping_frame[p + 1]];
        }
        owner[p] = 0;
        expected[p] = 0;
      }
    }
    assert(memcmp(table, expected, sizeof(table)) == 0);
    // All of a frame object stays for as long as any part of it is in use.
    if (counts[i] != 0) {
      for (size_t p = 0; p < counts[i]; ++p) {
        bool used = held[i] || mapped[i] != 0;
        if (used) {
          assert(!is_free(pages[i][p]));
        }
      }
    }
    if (frames[i] != NULL && !held[i] && mapped[i] == 0) {
      frames[i] = NULL;
      counts[i] = 0;
    }
  }

  // Destroying a space releases what is mapped, but not what is still held.
  user_space_destroy(&space);
  for (size_t i = 0; i < FRAMES; ++i) {
    if (held[i]) {
      assert(!is_free(pages[i][0]) && frames[i]->references == 1);
      frame_release(frames[i]);
    }
  }
}

int main(void) {
  assert(pmm_init() == PMM_OK);
  assert(init_frames() == 0 && init_user_spaces() == 0);
  assert(frame_create(0) == NULL && frame_create(SIZE_MAX) == NULL);
  srand(1);
  // Let the caches take what they need, to count the rest.
  test_random();
  for (int scattered = 0; scattered < 2; ++scattered) {
    if (scattered) {
      fragment();
    }
    size_t before = pmm_free_count();
    assert(frame_create(before + 1) == NULL);
    test_contents(scattered);
    test_views();
    test_random();
    assert(pmm_free_count() == before);
  }
  puts("User memory tests passed.");
}
