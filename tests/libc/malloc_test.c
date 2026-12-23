/* Host test of malloc. Run from the repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror -pthread \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Itests/libc/include -Icommon/include -idirafter userspace/libs/libmoss/include \
 -idirafter userspace/libs/libsyscall/include \
 tests/libc/malloc_test.c -o /tmp/malloc_test && /tmp/malloc_test
 */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

// These have the same values in the system calls.
#undef PROT_NONE
#undef PROT_READ
#undef PROT_WRITE
#undef PROT_EXEC

// Keep the functions apart from those of the host.
#define malloc os_malloc
#define calloc os_calloc
#define free os_free
#define realloc os_realloc
#include "../../userspace/libs/libmoss/src/malloc.c"

#define POINTERS 600
#define STEPS 300000
#define THREADS 8

// Pages which may be mapped, and those which are.
static size_t page_limit = SIZE_MAX;
static size_t pages;
static size_t map_calls;
static size_t frame_references;
static bool refuse_map;
// Called while memory is being mapped, as if by another thread.
static void (*during_map)(void);

void log_line(const char* format, ...) {
  (void)format;
}

void sys_yield(void) {
  sched_yield();
}

int sys_frame_alloc(size_t count, uint32_t slot, uint32_t* out) {
  assert(slot == CAP_SLOT_ANY && count != 0);
  if (count > page_limit ||
      __atomic_load_n(&pages, __ATOMIC_SEQ_CST) > page_limit - count ||
      count > UINT32_MAX) {
    return SYS_ERR_NO_MEM;
  }
  __atomic_fetch_add(&frame_references, 1, __ATOMIC_SEQ_CST);
  *out = (uint32_t)count;
  return SYS_OK;
}

int sys_cap_delete(uint32_t slot) {
  (void)slot;
  __atomic_fetch_sub(&frame_references, 1, __ATOMIC_SEQ_CST);
  return SYS_OK;
}

int vm_map(uint32_t slot, size_t offset, size_t size, uint32_t access,
           void** address) {
  assert(offset == 0 && size == MAP_TO_END &&
         access == (PROT_READ | PROT_WRITE));
  if (refuse_map) {
    return SYS_ERR_NO_MEM;
  }
  void (*call)(void) = during_map;
  if (call != NULL) {
    during_map = NULL;
    call();
  }
  void* mapped = mmap(NULL, slot * (size_t)FRAME_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mapped != MAP_FAILED);
  __atomic_fetch_add(&pages, slot, __ATOMIC_SEQ_CST);
  __atomic_fetch_add(&map_calls, 1, __ATOMIC_SEQ_CST);
  *address = mapped;
  return SYS_OK;
}

int vm_unmap(const volatile void* address, size_t size) {
  assert(size % FRAME_SIZE == 0 && (uintptr_t)address % FRAME_SIZE == 0);
  assert(munmap((void*)address, size) == 0);
  __atomic_fetch_sub(&pages, size / FRAME_SIZE, __ATOMIC_SEQ_CST);
  return SYS_OK;
}

// Check every list against the bitmaps, and each free block against its neighbours.
static void check_heap(void) {
  bool found_spare = spare == NULL;
  for (size_t level = 0; level < LEVELS; ++level) {
    assert(((used_levels >> level) & 1) == (used_lists[level] != 0));
    for (size_t list = 0; list < LISTS; ++list) {
      struct block* previous = NULL;
      struct block* block = free_blocks[level][list];
      assert(((used_lists[level] >> list) & 1) == (block != NULL));
      for (; block != NULL; previous = block, block = block->next_free) {
        size_t block_level;
        size_t block_list;
        find_list(block_size(block), &block_level, &block_list);
        assert(block_level == level && block_list == list);
        assert(block_state(block) == STATE_FREE);
        assert(block->previous_free == previous);
        assert(block_after(block)->previous == block);
        // Free neighbours are always joined.
        assert(block_state(block_after(block)) == STATE_USED);
        assert(block->previous == NULL ||
               (block_state(block->previous) == STATE_USED &&
                block_after(block->previous) == block));
        // Only one arena is kept without a use.
        assert(!is_whole_arena(block) || block == spare);
        found_spare = found_spare || block == spare;
      }
    }
  }
  assert(found_spare);
}

struct item {
  uint8_t* data;
  size_t size;
  uint8_t value;
};

static size_t random_size(unsigned* seed) {
  switch (rand_r(seed) % 16) {
    case 0:
      return LARGE_SIZE - 40 + (size_t)rand_r(seed) % 80;
    case 1:
      return (size_t)rand_r(seed) % (3 * ARENA_SIZE);
    case 2:
    case 3:
    case 4:
      return (size_t)rand_r(seed) % LARGE_SIZE;
    default:
      return (size_t)rand_r(seed) % 600;
  }
}

static void check_item(const struct item* item) {
  for (size_t i = 0; i < item->size; ++i) {
    assert(item->data[i] == item->value);
  }
}

static void resize(struct item* item, unsigned* seed) {
  size_t size = random_size(seed);
  uint8_t* data = realloc(item->data, size);
  if (data == NULL) {
    // It is unchanged.
    assert(size > item->size);
    check_item(item);
    return;
  }
  assert((uintptr_t)data % ALIGNMENT == 0);
  item->data = data;
  if (size < item->size) {
    item->size = size;
  }
  check_item(item);
  item->size = size;
  memset(data, item->value, size);
}

static void toggle(struct item* item, unsigned* seed) {
  if (item->data != NULL && rand_r(seed) % 2) {
    resize(item, seed);
    return;
  }
  if (item->data != NULL) {
    check_item(item);
    free(item->data);
    item->data = NULL;
    return;
  }
  item->size = random_size(seed);
  bool clear = rand_r(seed) % 2;
  item->data = clear ? calloc(1, item->size) : malloc(item->size);
  if (item->data == NULL) {
    return;
  }
  assert((uintptr_t)item->data % ALIGNMENT == 0);
  if (clear) {
    item->value = 0;
    check_item(item);
  }
  item->value = (uint8_t)rand_r(seed);
  memset(item->data, item->value, item->size);
}

// Filling each allocation with its own value shows any overlap.
static void test_random(size_t limit) {
  static struct item items[POINTERS];
  unsigned seed = 1;
  page_limit = limit;
  size_t failed = 0;
  for (size_t step = 0; step < STEPS; ++step) {
    struct item* item = &items[(size_t)rand_r(&seed) % POINTERS];
    bool was_free = item->data == NULL;
    toggle(item, &seed);
    failed += was_free && item->data == NULL;
    if (step % 64 == 0) {
      check_heap();
    }
  }
  assert((failed != 0) == (limit != SIZE_MAX));
  for (size_t i = 0; i < POINTERS; ++i) {
    free(items[i].data);
    items[i].data = NULL;
  }
  check_heap();
  page_limit = SIZE_MAX;
  assert(spare != NULL && pages == ARENA_SIZE / FRAME_SIZE);
  assert(frame_references == 0);
}

static void test_limits(void) {
  free(NULL);
  void* a = malloc(0);
  void* b = malloc(0);
  assert(a != NULL && b != NULL && a != b);
  free(a);
  free(b);
  assert(malloc(SIZE_MAX) == NULL && malloc(SIZE_MAX - FRAME_SIZE) == NULL);
  assert(calloc(SIZE_MAX / 2, 3) == NULL);
  assert(calloc((size_t)1 << 32, (size_t)1 << 32) == NULL);
  a = calloc(0, 8);
  assert(a != NULL);
  free(a);

  // A freed block suits the same size again, whatever is around it.
  for (size_t size = 1; size < 20000; size += 1 + size / 9) {
    a = malloc(size);
    b = malloc(1);
    free(a);
    void* c = malloc(size);
    assert(c == a);
    free(b);
    free(c);
  }

  // Repeating an allocation needs no system calls.
  size_t calls = map_calls;
  for (int i = 0; i < 1000; ++i) {
    free(malloc(100));
  }
  assert(map_calls == calls);

  // A large one can have the memory of the spare arena.
  assert(spare != NULL);
  page_limit = pages;
  a = malloc(ARENA_SIZE - HEADER_SIZE);
  assert(a != NULL && spare == NULL);
  assert(malloc(1) == NULL);
  free(a);
  assert(pages == 0);
  page_limit = SIZE_MAX;

  // Nothing is kept if there is memory but it cannot be mapped.
  refuse_map = true;
  assert(malloc(1) == NULL && malloc(ARENA_SIZE) == NULL);
  refuse_map = false;
  assert(frame_references == 0 && pages == 0);

  // The biggest small block fits in a new arena.
  a = malloc(LARGE_SIZE - 1);
  assert(a != NULL && pages == ARENA_SIZE / FRAME_SIZE);
  free(a);
}

static void* freed_during_map[3];

static void free_during_map(void) {
  free(freed_during_map[0]);
  free(freed_during_map[1]);
  free(freed_during_map[2]);
}

// Room which appears while an arena is being mapped is used instead of it.
static void test_race(void) {
  const size_t arena_pages = ARENA_SIZE / FRAME_SIZE;
  assert(spare != NULL && pages == arena_pages);
  char* first = malloc(20000);
  char* second = malloc(20000);
  char* third = malloc(20000);
  // The arena is kept, as there is no other spare one.
  freed_during_map[0] = second;
  freed_during_map[1] = NULL;
  during_map = free_during_map;
  assert(malloc(20000) == second);
  assert(spare != NULL && pages == 2 * arena_pages);
  check_heap();
  // It is not, if another one has become free as well.
  freed_during_map[1] = malloc(30000);
  freed_during_map[2] = malloc(30000);
  assert(spare == NULL && pages == 2 * arena_pages);
  during_map = free_during_map;
  assert(malloc(20000) == second);
  assert(during_map == NULL && spare != NULL && pages == 2 * arena_pages);
  check_heap();
  free(first);
  free(second);
  free(third);
  assert(pages == arena_pages);
  check_heap();
}

static void test_resizing(void) {
  assert(spare != NULL);
  // It stays where it is while there is room, and gives back what it does not need.
  uint8_t* a = realloc(NULL, 100);
  memset(a, 7, 100);
  assert(realloc(a, 20000) == a && realloc(a, 100) == a);
  uint8_t* b = malloc(100);
  assert(b == a + 112 + HEADER_SIZE);
  for (size_t i = 0; i < 100; ++i) {
    assert(a[i] == 7);
  }
  // Exactly the room which another leaves.
  uint8_t* c = malloc(100);
  free(b);
  assert(realloc(a, 112 + HEADER_SIZE + 112) == a);
  check_heap();
  uint8_t* moved = realloc(a, 112 + HEADER_SIZE + 113);
  assert(moved != a && moved[99] == 7);
  free(c);
  free(moved);
  check_heap();

  // Within its pages, a large one stays.
  size_t calls = map_calls;
  a = malloc(ARENA_SIZE);
  assert(realloc(a, ARENA_SIZE + 100) == a && map_calls == calls + 1);
  a[0] = 9;
  assert(realloc(a, SIZE_MAX) == NULL && a[0] == 9);
  // Making it smaller works even without memory to move it to.
  assert(release_spare());
  page_limit = pages;
  assert(realloc(a, 10) == a && realloc(a, 2 * ARENA_SIZE) == NULL);
  page_limit = SIZE_MAX;
  b = realloc(a, 10);
  assert(b != a && b[0] == 9 && pages == ARENA_SIZE / FRAME_SIZE);
  b = realloc(b, 0);
  assert(b != NULL);
  free(b);
}

static void* run_thread(void* arg) {
  static struct item items[THREADS][POINTERS];
  size_t index = (size_t)arg;
  unsigned seed = (unsigned)index + 10;
  for (size_t step = 0; step < STEPS / 4; ++step) {
    toggle(&items[index][(size_t)rand_r(&seed) % (POINTERS / 8)], &seed);
  }
  for (size_t i = 0; i < POINTERS; ++i) {
    free(items[index][i].data);
  }
  return NULL;
}

static void test_threads(void) {
  pthread_t threads[THREADS];
  for (size_t i = 0; i < THREADS; ++i) {
    assert(pthread_create(&threads[i], NULL, run_thread, (void*)i) == 0);
  }
  for (size_t i = 0; i < THREADS; ++i) {
    assert(pthread_join(threads[i], NULL) == 0);
  }
  check_heap();
  assert(pages == ARENA_SIZE / FRAME_SIZE && frame_references == 0);
}

static void free_twice(void) {
  char* a = malloc(40);
  char* keep = malloc(40);
  free(a);
  free(a);
  free(keep);
}

// The second block has been joined with the first, and no longer exists.
static void free_joined_twice(void) {
  char* a = malloc(40);
  char* b = malloc(40);
  malloc(40);
  free(a);
  free(b);
  free(b);
}

static void free_inside(void) {
  char* a = calloc(1, 400);
  free(a + 160);
}

static void free_misaligned(void) {
  free((char*)malloc(40) + 8);
}

static void write_past_end(void) {
  char* a = malloc(48);
  malloc(48);
  memset(a, 0x55, 56);
  free(a);
}

static void write_after_free(void) {
  static struct block other;
  struct block* wrong = &other;
  char* a = malloc(48);
  malloc(48);
  free(a);
  // Replace the link to the next free block.
  memcpy(a, &wrong, sizeof(wrong));
  malloc(48);
}

static void resize_after_free(void) {
  char* a = malloc(48);
  malloc(48);
  free(a);
  realloc(a, 40);
}

static void resize_past_end(void) {
  char* a = malloc(48);
  malloc(48);
  memset(a, 0x55, 56);
  realloc(a, 100);
}

static void free_large_twice(void) {
  char* a = malloc(ARENA_SIZE);
  free(a);
  free(a);
}

// How this computer reports that malloc stopped the process on purpose.
static int trap_signal(void) {
  pid_t child = fork();
  if (child == 0) {
    corrupted();
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
  assert(WTERMSIG(status) != SIGSEGV);
  return WTERMSIG(status);
}

static void test_misuse(void) {
  void (*const mistakes[])(void) = {
      free_twice,       free_joined_twice, free_inside,
      free_misaligned,  write_past_end,    write_after_free,
      free_large_twice, resize_after_free, resize_past_end,
  };
  for (size_t i = 0; i < sizeof(mistakes) / sizeof(mistakes[0]); ++i) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      mistakes[i]();
      _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    // Memory which is no longer mapped cannot be checked, but faults anyway.
    int expected = mistakes[i] == free_large_twice ? SIGSEGV : trap_signal();
    if (!WIFSIGNALED(status) || WTERMSIG(status) != expected) {
      printf("mistake %zu was not noticed\n", i);
      exit(1);
    }
  }
}

int main(void) {
  test_random(SIZE_MAX);
  test_random(600);
  test_limits();
  test_race();
  test_resizing();
  test_threads();
  test_misuse();
  printf("malloc tests passed\n");
  return 0;
}
