/* Compare capability tables with a plain array. Run from the repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Itests/dma/include -Ikernel/include -Icommon/include \
 -idirafter kernel/arch/riscv64/include \
 tests/proc/cap_table_test.c \
 kernel/proc/capabilities.c common/memory.c \
 -o /tmp/cap_table_test && /tmp/cap_table_test
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <common/syscall.h>
#include <memory/budget.h>
#include <memory/frame.h>
#include <dma/dma.h>
#include <dma/frame.h>
#include <ipc/channel.h>
#include <ipc/notification.h>
#include <irq/irq.h>
#include <proc/process.h>
#include <proc/task.h>

bool arch_interrupts_enabled(void) {
  return false;
}
void arch_interrupts_enable(void) {}
void arch_interrupts_disable(void) {}
virt_addr_t arch_phys_to_virt(phys_addr_t phys) {
  return phys;
}
phys_addr_t arch_virt_to_phys(virt_addr_t virt) {
  return virt;
}

static struct process process;
static size_t pages;
static size_t page_limit = SIZE_MAX;
static long references;

struct process* process_from_capabilities(struct capability_table* table) {
  assert(table == &process.capabilities);
  return &process;
}

enum pmm_result budget_pmm_alloc(struct memory_budget* budget, size_t frames,
                                 uintptr_t* out) {
  assert(budget == NULL && frames == 1);
  if (pages == page_limit) {
    return PMM_ERROR_NO_FREE_FRAME;
  }
  ++pages;
  void* page = aligned_alloc(PMM_FRAME_SIZE, PMM_FRAME_SIZE);
  memset(page, 0xa5, PMM_FRAME_SIZE);
  *out = arch_virt_to_phys((virt_addr_t)page);
  return PMM_OK;
}

void budget_pmm_free(struct memory_budget* budget, uintptr_t base,
                     size_t frames) {
  assert(budget == NULL && frames == 1 && pages != 0);
  --pages;
  free((void*)arch_phys_to_virt(base));
}

void notification_retain(struct notification* object) {
  (void)object;
  ++references;
}

void notification_release(struct notification* object) {
  (void)object;
  --references;
}

#define UNUSED(name, type)                                                     \
  void name(type* object) {                                                    \
    (void)object;                                                              \
    abort();                                                                   \
  }
UNUSED(channel_endpoint_retain, struct channel_endpoint)
UNUSED(channel_endpoint_release, struct channel_endpoint)
UNUSED(channel_endpoint_detach, struct channel_endpoint)
UNUSED(dma_ctx_retain, struct dma_ctx)
UNUSED(dma_ctx_release, struct dma_ctx)
UNUSED(dma_frame_retain, struct dma_frame)
UNUSED(dma_frame_release, struct dma_frame)
UNUSED(irq_retain, struct irq)
UNUSED(irq_release, struct irq)
UNUSED(frame_retain, struct frame_object)
UNUSED(frame_release, struct frame_object)
UNUSED(process_retain, struct process)
UNUSED(process_release, struct process)
UNUSED(task_retain, struct task)
UNUSED(task_release, struct task)

// What should be in each slot, or zero.
static uint64_t model[CAP_TABLE_MAX_SLOTS];
static size_t in_block[CAP_TABLE_MAX_BLOCKS];
static size_t in_first;
static size_t blocks;

static void set(size_t slot, uint64_t value) {
  assert((model[slot] == 0) != (value == 0));
  model[slot] = value;
  if (slot < CAP_TABLE_FIRST_SLOTS) {
    in_first += value != 0 ? 1 : (size_t)-1;
    return;
  }
  size_t* count = &in_block[(slot - CAP_TABLE_FIRST_SLOTS) / CAP_BLOCK_SLOTS];
  blocks -= *count != 0;
  *count += value != 0 ? 1 : (size_t)-1;
  blocks += *count != 0;
}

// The first empty slot without adding a block, or else the first in a new one.
static size_t expected_slot(void) {
  for (size_t i = 1; i < CAP_TABLE_FIRST_SLOTS; ++i) {
    if (model[i] == 0) {
      return i;
    }
  }
  size_t added = CAP_TABLE_MAX_SLOTS;
  for (size_t i = 0; i < CAP_TABLE_MAX_BLOCKS; ++i) {
    size_t start = CAP_TABLE_FIRST_SLOTS + i * CAP_BLOCK_SLOTS;
    if (in_block[i] == 0) {
      added = added == CAP_TABLE_MAX_SLOTS ? start : added;
    } else if (in_block[i] != CAP_BLOCK_SLOTS) {
      while (model[start] != 0) {
        ++start;
      }
      return start;
    }
  }
  return added;
}

static struct capability new_cap(void) {
  static uint64_t next = 1;
  ++references;
  return (struct capability){
      .type = CAP_TYPE_NOTIFICATION, .rights = CAP_RIGHT_READ, .badge = next++};
}

static int insert(cap_ptr_t slot) {
  struct capability cap = new_cap();
  size_t expected = slot == CAP_SLOT_ANY ? expected_slot() : slot;
  bool new_block =
      expected >= CAP_TABLE_FIRST_SLOTS && expected < CAP_TABLE_MAX_SLOTS &&
      in_block[(expected - CAP_TABLE_FIRST_SLOTS) / CAP_BLOCK_SLOTS] == 0;
  int wanted =
      expected >= CAP_TABLE_MAX_SLOTS
          ? (slot == CAP_SLOT_ANY ? SYS_ERR_NO_SLOT : SYS_ERR_INVALID_ARG)
      : model[expected] != 0             ? SYS_ERR_ALREADY_MAPPED
      : new_block && pages == page_limit ? SYS_ERR_NO_MEM
                                         : SYS_OK;
  cap_ptr_t assigned = 0;
  int result = cap_table_insert(&process.capabilities, slot, &cap, &assigned);
  assert(result == wanted);
  if (result == SYS_OK) {
    assert(assigned == expected);
    set(assigned, cap.badge);
  } else {
    --references;
  }
  assert(pages == blocks);
  return result;
}

static void check(size_t slot) {
  struct capability cap;
  int result = cap_table_lookup(&process.capabilities, (cap_ptr_t)slot,
                                CAP_TYPE_NOTIFICATION, 0, &cap);
  bool used = slot < CAP_TABLE_MAX_SLOTS && model[slot] != 0;
  assert(result == (used ? SYS_OK : SYS_ERR_INVALID_CAP));
  assert(!used || cap.badge == model[slot]);
}

static void take(size_t slot) {
  struct capability cap;
  int result = cap_table_take(&process.capabilities, (cap_ptr_t)slot,
                              CAP_TYPE_NONE, 0, &cap);
  bool used = slot < CAP_TABLE_MAX_SLOTS && model[slot] != 0;
  assert(result == (used ? SYS_OK : SYS_ERR_INVALID_CAP));
  if (used) {
    assert(cap.badge == model[slot]);
    set(slot, 0);
    cap_release(&cap);
  }
  assert(pages == blocks);
}

static void test_reserve(void) {
  cap_table_init(&process.capabilities);
  page_limit = 1;

  // Fill all first_slots (1..63) and all but two slots of block 0.
  cap_ptr_t held[CAP_TABLE_FIRST_SLOTS + CAP_BLOCK_SLOTS];
  size_t held_count = 0;
  for (size_t i = 0; i < CAP_TABLE_FIRST_SLOTS - 1 + CAP_BLOCK_SLOTS - 2; ++i) {
    struct capability cap = new_cap();
    assert(cap_table_insert(&process.capabilities, CAP_SLOT_ANY, &cap,
                            &held[held_count++]) == SYS_OK);
  }
  assert(pages == 1);

  // Reserving 3 slots needs a second block, which fails with NO_MEM and must
  // roll back the 2 slots it took from block 0.
  cap_ptr_t slots[4] = {0};
  assert(cap_table_reserve(&process.capabilities, 3, slots) == SYS_ERR_NO_MEM);
  assert(pages == 1);

  // Reserving 2 slots succeeds, hides them from lookup/take/insert, and
  // unreserving returns them cleanly.
  assert(cap_table_reserve(&process.capabilities, 2, slots) == SYS_OK);
  struct capability out;
  struct capability probe = new_cap();
  for (size_t i = 0; i < 2; ++i) {
    assert(cap_table_lookup(&process.capabilities, slots[i], CAP_TYPE_NONE, 0,
                            &out) == SYS_ERR_INVALID_CAP);
    assert(cap_table_take(&process.capabilities, slots[i], CAP_TYPE_NONE, 0,
                          &out) == SYS_ERR_INVALID_CAP);
    assert(cap_table_insert(&process.capabilities, slots[i], &probe, NULL) ==
           SYS_ERR_ALREADY_MAPPED);
  }
  --references;
  cap_table_unreserve(&process.capabilities, slots, 2);

  // Reserving and committing populates the exact reserved slots.
  assert(cap_table_reserve(&process.capabilities, 2, slots) == SYS_OK);
  struct capability caps[2] = {new_cap(), new_cap()};
  assert(cap_table_commit(&process.capabilities, slots, caps, 2) == SYS_OK);
  for (size_t i = 0; i < 2; ++i) {
    assert(cap_table_take(&process.capabilities, slots[i],
                          CAP_TYPE_NOTIFICATION, 0, &out) == SYS_OK);
    assert(out.badge == caps[i].badge);
    cap_release(&out);
  }

  // Destroying a table while slots are reserved in a block lets commit fail
  // cleanly and free the block without leaking references or pages.
  assert(cap_table_reserve(&process.capabilities, 2, slots) == SYS_OK);
  cap_table_destroy(&process.capabilities);
  assert(references == 0 && pages == 1);
  caps[0] = new_cap();
  caps[1] = new_cap();
  assert(cap_table_commit(&process.capabilities, slots, caps, 2) ==
         SYS_ERR_INVALID_CAP);
  cap_release(&caps[0]);
  cap_release(&caps[1]);
  assert(references == 0 && pages == 0);
}

int main(void) {
  cap_table_init(&process.capabilities);
  // What follows the table must not be taken for a block.
  process.next_unused = (struct process*)8;
  for (int round = 0; round < 40; ++round) {
    srand((unsigned)round);
    // Near the start, across a few blocks, or everywhere.
    size_t range = round % 3 == 0   ? 100
                   : round % 3 == 1 ? 600
                                    : CAP_TABLE_MAX_SLOTS + 10;
    page_limit = round % 4 == 3 ? 2 : SIZE_MAX;
    for (int i = 0; i < 20000; ++i) {
      // Alternate between filling and emptying.
      int bias = i / 2000 % 2 == 0 ? 7 : 3;
      size_t slot = (size_t)rand() % range;
      if (rand() % 10 < bias) {
        insert(rand() % 4 != 0 ? CAP_SLOT_ANY : (cap_ptr_t)slot);
      } else {
        take(slot);
      }
      check((size_t)rand() % range);
    }
    if (round == 5) {
      while (insert(CAP_SLOT_ANY) == SYS_OK) {}
      assert(blocks == CAP_TABLE_MAX_BLOCKS);
      assert(in_first >= CAP_TABLE_FIRST_SLOTS - 1);
    }
    for (size_t i = 0; i < CAP_TABLE_MAX_SLOTS; ++i) {
      check(i);
    }
    if (round % 2 == 0) {
      for (size_t i = 0; i < CAP_TABLE_MAX_SLOTS; ++i) {
        take(i);
      }
      assert(references == 0 && pages == 0);
    }
  }
  page_limit = SIZE_MAX;
  insert(CAP_TABLE_MAX_SLOTS - 1);
  check(CAP_SLOT_ANY);
  check(CAP_TABLE_MAX_SLOTS);
  cap_table_destroy(&process.capabilities);
  assert(references == 0 && pages == 0);
  struct capability cap = new_cap();
  assert(cap_table_insert(&process.capabilities, CAP_SLOT_ANY, &cap, NULL) ==
         SYS_ERR_INVALID_CAP);
  --references;
  test_reserve();
  puts("capability table tests passed");
  return 0;
}
