#include <stdlib.h>

#include <log.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <vm.h>

// Small blocks are cut from arenas. Free blocks are listed by size, with bitmaps of
// the lists which have any, so that finding one takes the same time however many
// there are ("two-level segregated fit"). Large blocks have their own mapping.

#define ALIGNMENT 16
#define ARENA_SIZE ((size_t)64 * 1024)
#define LARGE_SIZE (ARENA_SIZE / 2)

// Sizes below LINEAR_SIZE have a list each. Each power of two from there on is
// divided into LISTS ranges.
#define LISTS 16
#define LISTS_SHIFT 4
#define LINEAR_SIZE (LISTS * ALIGNMENT)
#define LINEAR_SHIFT 8
#define LEVELS 9

// The state shares a word with the size. Other values show corruption.
#define STATE_MASK ((size_t)ALIGNMENT - 1)
#define STATE_USED 0x5
#define STATE_FREE 0xa
#define STATE_LARGE 0x6

struct block {
  struct block* previous;  // The one before it in memory, or NULL.
  size_t size_and_state;   // Without this header.
  // The rest is only valid while the block is free.
  struct block* next_free;
  struct block* previous_free;
};

#define HEADER_SIZE offsetof(struct block, next_free)
#define MIN_SIZE (sizeof(struct block) - HEADER_SIZE)

_Static_assert(HEADER_SIZE == ALIGNMENT && MIN_SIZE == ALIGNMENT,
               "Blocks must stay aligned");
_Static_assert(LINEAR_SIZE == 1 << LINEAR_SHIFT, "Sizes must follow on");
_Static_assert(ARENA_SIZE == (size_t)1 << (LINEAR_SHIFT + LEVELS - 1),
               "The lists must cover all sizes in an arena");

// Each arena starts with a block and ends with the header of a used one of size zero.
#define ARENA_BLOCK_SIZE (ARENA_SIZE - 2 * HEADER_SIZE)

static bool locked;
// All that follows is protected by the lock.
static uint32_t used_levels;
static uint32_t used_lists[LEVELS];
static struct block* free_blocks[LEVELS][LISTS];
// An arena which is entirely free, kept because it is likely to be needed again.
static struct block* spare;

static void lock(void) {
  while (__atomic_exchange_n(&locked, true, __ATOMIC_ACQUIRE)) {
    sys_yield();
  }
}

static void unlock(void) {
  __atomic_store_n(&locked, false, __ATOMIC_RELEASE);
}

static _Noreturn void corrupted(void) {
  log_line("libmoss: bad free, or memory overwritten outside an allocation");
  // Unlike sys_exit, this ends all threads.
  __builtin_trap();
}

static size_t block_size(const struct block* block) {
  return block->size_and_state & ~STATE_MASK;
}

static size_t block_state(const struct block* block) {
  return block->size_and_state & STATE_MASK;
}

static struct block* block_after(struct block* block) {
  return (struct block*)((uint8_t*)block + HEADER_SIZE + block_size(block));
}

static bool is_whole_arena(struct block* block) {
  return block_size(block) == ARENA_BLOCK_SIZE;
}

// Find the list for blocks of a size.
static void find_list(size_t size, size_t* level, size_t* list) {
  if (size < LINEAR_SIZE) {
    *level = 0;
    *list = size / ALIGNMENT;
    return;
  }
  size_t shift = 63 - (size_t)__builtin_clzll(size);
  *level = shift - LINEAR_SHIFT + 1;
  *list = (size >> (shift - LISTS_SHIFT)) - LISTS;
}

static void list_add(struct block* block) {
  size_t level;
  size_t list;
  find_list(block_size(block), &level, &list);
  struct block* first = free_blocks[level][list];
  block->next_free = first;
  block->previous_free = NULL;
  if (first != NULL) {
    first->previous_free = block;
  }
  free_blocks[level][list] = block;
  used_lists[level] |= 1u << list;
  used_levels |= 1u << level;
}

static void list_remove(struct block* block) {
  size_t level;
  size_t list;
  find_list(block_size(block), &level, &list);
  struct block* next = block->next_free;
  struct block* previous = block->previous_free;
  // Something may have written to it after it was freed.
  if ((next != NULL && next->previous_free != block) ||
      (previous != NULL ? previous->next_free != block
                        : free_blocks[level][list] != block)) {
    corrupted();
  }
  if (next != NULL) {
    next->previous_free = previous;
  }
  if (previous != NULL) {
    previous->next_free = next;
    return;
  }
  free_blocks[level][list] = next;
  if (next == NULL) {
    used_lists[level] &= ~(1u << list);
    if (used_lists[level] == 0) {
      used_levels &= ~(1u << level);
    }
  }
}

// The size must be from small_block_size. As it is the smallest in its list, any
// block there is large enough.
static struct block* find_block(size_t size) {
  size_t level;
  size_t list;
  find_list(size, &level, &list);
  uint32_t lists = used_lists[level] & (~0u << list);
  if (lists == 0) {
    uint32_t levels = used_levels & (~0u << (level + 1));
    if (levels == 0) {
      return NULL;
    }
    level = (size_t)__builtin_ctz(levels);
    lists = used_lists[level];
  }
  return free_blocks[level][__builtin_ctz(lists)];
}

// Mark a block as used, and give back what follows the first bytes if that is large
// enough for a block. The one after it must not be free.
static void use_block(struct block* block, size_t size) {
  struct block* after = block_after(block);
  size_t left = block_size(block) - size;
  if (left < HEADER_SIZE + MIN_SIZE) {
    block->size_and_state = block_size(block) | STATE_USED;
    after->previous = block;
    return;
  }
  block->size_and_state = size | STATE_USED;
  struct block* rest = block_after(block);
  rest->previous = block;
  rest->size_and_state = (left - HEADER_SIZE) | STATE_FREE;
  after->previous = rest;
  list_add(rest);
}

static void* take_block(size_t size) {
  struct block* block = find_block(size);
  if (block == NULL) {
    return NULL;
  }
  list_remove(block);
  if (block == spare) {
    spare = NULL;
  }
  use_block(block, size);
  return (uint8_t*)block + HEADER_SIZE;
}

static void* map_pages(size_t size) {
  uint32_t frame;
  if (sys_frame_alloc(size / FRAME_SIZE, CAP_SLOT_ANY, &frame) != SYS_OK) {
    return NULL;
  }
  void* address = NULL;
  if (vm_map(frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &address) !=
      SYS_OK) {
    address = NULL;
  }
  // The mapping keeps the memory.
  sys_cap_delete(frame);
  return address;
}

static void unmap_pages(void* address, size_t size) {
  if (vm_unmap(address, size) != SYS_OK) {
    corrupted();
  }
}

static bool release_spare(void) {
  lock();
  struct block* arena = spare;
  if (arena != NULL) {
    list_remove(arena);
    spare = NULL;
  }
  unlock();
  if (arena == NULL) {
    return false;
  }
  unmap_pages(arena, ARENA_SIZE);
  return true;
}

// The size of the mapping for a large block, or zero if that overflows.
static size_t large_mapping_size(size_t size) {
  if (size > SIZE_MAX - HEADER_SIZE - (FRAME_SIZE - 1)) {
    return 0;
  }
  return (size + HEADER_SIZE + FRAME_SIZE - 1) & ~((size_t)FRAME_SIZE - 1);
}

static void* allocate_large(size_t size) {
  size = large_mapping_size(size);
  if (size == 0) {
    return NULL;
  }
  struct block* block = map_pages(size);
  if (block == NULL && release_spare()) {
    block = map_pages(size);
  }
  if (block == NULL) {
    return NULL;
  }
  block->size_and_state = (size - HEADER_SIZE) | STATE_LARGE;
  return (uint8_t*)block + HEADER_SIZE;
}

// Round up to the smallest size in a list, at most a sixteenth more. So a block which
// is freed always suits the next request for the same size.
static size_t small_block_size(size_t size) {
  if (size < MIN_SIZE) {
    return MIN_SIZE;
  }
  size_t step = ALIGNMENT;
  if (size >= LINEAR_SIZE) {
    size_t shift = 63 - (size_t)__builtin_clzll(size);
    step = (size_t)1 << (shift - LISTS_SHIFT);
  }
  return (size + step - 1) & ~(step - 1);
}

static void* allocate_small(size_t size) {
  size = small_block_size(size);
  lock();
  void* pointer = take_block(size);
  unlock();
  if (pointer != NULL) {
    return pointer;
  }
  // Others can use the heap meanwhile.
  struct block* arena = map_pages(ARENA_SIZE);
  if (arena == NULL) {
    return NULL;
  }
  arena->previous = NULL;
  arena->size_and_state = ARENA_BLOCK_SIZE | STATE_FREE;
  struct block* end = block_after(arena);
  end->previous = arena;
  end->size_and_state = STATE_USED;
  lock();
  pointer = take_block(size);
  if (pointer == NULL) {
    list_add(arena);
    pointer = take_block(size);
    arena = NULL;
  } else if (spare == NULL) {
    // Another thread has made room in the meantime.
    list_add(arena);
    spare = arena;
    arena = NULL;
  }
  unlock();
  if (arena != NULL) {
    unmap_pages(arena, ARENA_SIZE);
  }
  return pointer;
}

void* malloc(size_t size) {
  return size >= LARGE_SIZE ? allocate_large(size) : allocate_small(size);
}

void* calloc(size_t count, size_t size) {
  size_t total;
  if (__builtin_mul_overflow(count, size, &total)) {
    return NULL;
  }
  void* pointer = malloc(total);
  // The kernel has already cleared new mappings.
  if (pointer != NULL && total < LARGE_SIZE) {
    memset(pointer, 0, total);
  }
  return pointer;
}

// Fails if something wrote over the header of a block or of those next to it.
static void check_neighbours(struct block* block) {
  struct block* before = block->previous;
  if (block_after(block)->previous != block ||
      (before != NULL && block_after(before) != block)) {
    corrupted();
  }
}

// Join a block with those next to it. Returns an arena to unmap, if any.
static struct block* release_block(struct block* block) {
  check_neighbours(block);
  struct block* after = block_after(block);
  struct block* before = block->previous;
  // Stays behind if it is joined, so that freeing it again is noticed.
  block->size_and_state = block_size(block) | STATE_FREE;
  if (block_state(after) == STATE_FREE) {
    list_remove(after);
    block->size_and_state += HEADER_SIZE + block_size(after);
  }
  if (before != NULL && block_state(before) == STATE_FREE) {
    list_remove(before);
    before->size_and_state += HEADER_SIZE + block_size(block);
    block = before;
  }
  block_after(block)->previous = block;
  if (is_whole_arena(block)) {
    if (spare != NULL) {
      return block;
    }
    spare = block;
  }
  list_add(block);
  return NULL;
}

static struct block* block_of(void* pointer) {
  if ((uintptr_t)pointer % ALIGNMENT != 0) {
    corrupted();
  }
  return (struct block*)((uint8_t*)pointer - HEADER_SIZE);
}

// Resize a small block without moving it, if there is room.
static bool resize_block(struct block* block, size_t size) {
  check_neighbours(block);
  struct block* after = block_after(block);
  size_t available = block_size(block);
  bool join = block_state(after) == STATE_FREE;
  if (join) {
    available += HEADER_SIZE + block_size(after);
  }
  if (available < size) {
    return false;
  }
  if (join) {
    list_remove(after);
    block->size_and_state = available | STATE_USED;
  }
  use_block(block, size);
  return true;
}

void free(void* pointer) {
  if (pointer == NULL) {
    return;
  }
  struct block* block = block_of(pointer);
  if (block_state(block) == STATE_LARGE) {
    unmap_pages(block, HEADER_SIZE + block_size(block));
    return;
  }
  lock();
  if (block_state(block) != STATE_USED) {
    corrupted();
  }
  struct block* arena = release_block(block);
  unlock();
  if (arena != NULL) {
    unmap_pages(arena, ARENA_SIZE);
  }
}

void* realloc(void* pointer, size_t size) {
  if (pointer == NULL) {
    return malloc(size);
  }
  struct block* block = block_of(pointer);
  size_t old_size;
  if (block_state(block) == STATE_LARGE) {
    old_size = block_size(block);
    if (size >= LARGE_SIZE &&
        large_mapping_size(size) == HEADER_SIZE + old_size) {
      return pointer;
    }
  } else {
    lock();
    if (block_state(block) != STATE_USED) {
      corrupted();
    }
    old_size = block_size(block);
    bool resized =
        size < LARGE_SIZE && resize_block(block, small_block_size(size));
    unlock();
    if (resized) {
      return pointer;
    }
  }
  void* moved = malloc(size);
  if (moved == NULL) {
    // It still fits where it is.
    return size <= old_size ? pointer : NULL;
  }
  memcpy(moved, pointer, size < old_size ? size : old_size);
  free(pointer);
  return moved;
}
