#include <proc/capabilities.h>

#include <arch/memory/layout.h>
#include <common/memory.h>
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

_Static_assert(sizeof(struct cap_block) <= PMM_FRAME_SIZE,
               "a block fits in a page");

void cap_table_init(struct capability_table* table) {
  if (table == NULL) {
    return;
  }

  memory_set(table, 0, sizeof(*table));
  spinlock_init(&table->lock);
  table->first_free = ~(uint64_t)1;
}

// These need the table to be locked.

// Returns NULL if the slot is in a block which does not exist, or in none.
static struct capability* find_slot(struct capability_table* table,
                                    cap_ptr_t slot) {
  if (slot < CAP_TABLE_FIRST_SLOTS) {
    return &table->first_slots[slot];
  }
  if (slot >= CAP_TABLE_MAX_SLOTS) {
    return NULL;
  }
  size_t index = slot - CAP_TABLE_FIRST_SLOTS;
  struct cap_block* block = table->blocks[index / CAP_BLOCK_SLOTS];
  return block != NULL ? &block->slots[index % CAP_BLOCK_SLOTS] : NULL;
}

static bool has_bits(const uint64_t* words, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (words[i] != 0) {
      return true;
    }
  }
  return false;
}

static size_t first_bit(const uint64_t* words) {
  size_t i = 0;
  while (words[i] == 0) {
    ++i;
  }
  return i * 64 + (size_t)__builtin_ctzll(words[i]);
}

static bool is_empty(const struct cap_block* block) {
  for (size_t i = 0; i < CAP_BLOCK_SLOTS; i += 64) {
    size_t count = CAP_BLOCK_SLOTS - i < 64 ? CAP_BLOCK_SLOTS - i : 64;
    if (block->free[i / 64] != UINT64_MAX >> (64 - count)) {
      return false;
    }
  }
  return true;
}

static struct memory_budget* budget_of(struct capability_table* table) {
  return process_from_capabilities(table)->budget;
}

static int add_block(struct capability_table* table, size_t number) {
  uintptr_t phys;
  if (budget_pmm_alloc(budget_of(table), 1, &phys) != PMM_OK) {
    return SYS_ERR_NO_MEM;
  }
  struct cap_block* block = (struct cap_block*)arch_phys_to_virt(phys);
  memory_set(block, 0, sizeof(*block));
  for (size_t i = 0; i < CAP_BLOCK_SLOTS; ++i) {
    block->free[i / 64] |= 1ULL << (i % 64);
  }
  table->blocks[number] = block;
  table->blocks_with_free[number / 64] |= 1ULL << (number % 64);
  return SYS_OK;
}

// Find an empty slot, adding a block if there is none.
static int pick_slot(struct capability_table* table, cap_ptr_t* out) {
  if (table->first_free != 0) {
    *out = (cap_ptr_t)first_bit(&table->first_free);
    return SYS_OK;
  }
  if (!has_bits(table->blocks_with_free, CAP_TABLE_MAX_BLOCKS / 64)) {
    size_t number = 0;
    while (number < CAP_TABLE_MAX_BLOCKS && table->blocks[number] != NULL) {
      ++number;
    }
    if (number == CAP_TABLE_MAX_BLOCKS) {
      return SYS_ERR_NO_SLOT;
    }
    int err = add_block(table, number);
    if (err != SYS_OK) {
      return err;
    }
  }
  size_t number = first_bit(table->blocks_with_free);
  *out = (cap_ptr_t)(CAP_TABLE_FIRST_SLOTS + number * CAP_BLOCK_SLOTS +
                     first_bit(table->blocks[number]->free));
  return SYS_OK;
}

static void fill_slot(struct capability_table* table, cap_ptr_t slot,
                      const struct capability* cap) {
  *find_slot(table, slot) = *cap;
  if (slot < CAP_TABLE_FIRST_SLOTS) {
    table->first_free &= ~(1ULL << slot);
    return;
  }
  size_t index = slot - CAP_TABLE_FIRST_SLOTS;
  size_t number = index / CAP_BLOCK_SLOTS;
  struct cap_block* block = table->blocks[number];
  index %= CAP_BLOCK_SLOTS;
  block->free[index / 64] &= ~(1ULL << (index % 64));
  if (!has_bits(block->free, CAP_BLOCK_WORDS)) {
    table->blocks_with_free[number / 64] &= ~(1ULL << (number % 64));
  }
}

// May free the block which contains the slot.
static void empty_slot(struct capability_table* table, cap_ptr_t slot) {
  *find_slot(table, slot) = (struct capability){0};
  if (slot < CAP_TABLE_FIRST_SLOTS) {
    if (slot != CAP_SLOT_NULL) {
      table->first_free |= 1ULL << slot;
    }
    return;
  }
  size_t index = slot - CAP_TABLE_FIRST_SLOTS;
  size_t number = index / CAP_BLOCK_SLOTS;
  struct cap_block* block = table->blocks[number];
  index %= CAP_BLOCK_SLOTS;
  block->free[index / 64] |= 1ULL << (index % 64);
  table->blocks_with_free[number / 64] |= 1ULL << (number % 64);
  if (is_empty(block)) {
    table->blocks[number] = NULL;
    table->blocks_with_free[number / 64] &= ~(1ULL << (number % 64));
    budget_pmm_free(budget_of(table), arch_virt_to_phys((virt_addr_t)block), 1);
  }
}

static void release_slots(struct capability_table* table, size_t first,
                          size_t count) {
  for (size_t i = first; i < first + count; ++i) {
    struct capability cap;
    if (cap_table_take(table, (cap_ptr_t)i, CAP_TYPE_NONE, 0, &cap) == SYS_OK) {
      cap_release(&cap);
    }
  }
}

void cap_table_destroy(struct capability_table* table) {
  bool irq = spin_lock_irqsave(&table->lock);
  table->closed = true;
  spin_unlock_irqrestore(&table->lock, irq);
  release_slots(table, 0, CAP_TABLE_FIRST_SLOTS);
  // Each block is freed with its last capability.
  for (size_t i = 0; i < CAP_TABLE_MAX_BLOCKS; ++i) {
    if (table->blocks[i] != NULL) {
      release_slots(table, CAP_TABLE_FIRST_SLOTS + i * CAP_BLOCK_SLOTS,
                    CAP_BLOCK_SLOTS);
    }
  }
}

static void cap_retain(const struct capability* cap) {
  if (cap->type == CAP_TYPE_CHANNEL) {
    channel_endpoint_retain(cap->object);
  } else if (cap->type == CAP_TYPE_NOTIFICATION) {
    notification_retain(cap->object);
  } else if (cap->type == CAP_TYPE_DMA_CONTEXT) {
    dma_ctx_retain(cap->object);
  } else if (cap->type == CAP_TYPE_IRQ) {
    irq_retain(cap->object);
  } else if (cap->type == CAP_TYPE_FRAME) {
    frame_retain(cap->object);
  } else if (cap->type == CAP_TYPE_DMA_MAPPING) {
    dma_frame_retain(cap->object);
  } else if (cap->type == CAP_TYPE_VSPACE) {
    process_retain(cap->object);
  } else if (cap->type == CAP_TYPE_CNODE) {
    process_retain(process_from_capabilities(cap->object));
  } else if (cap->type == CAP_TYPE_TASK) {
    task_retain(cap->object);
  }
}

// Capabilities to a process or its tasks do not keep it alive from its own table.
// Otherwise one which was never started could last forever. Call these with the
// table locked, after adding and before removing one.

// Returns whether to drop a reference to the process once the table is unlocked.
static bool own_slot_added(struct capability_table* table,
                           const struct capability* cap) {
  if (cap->type == CAP_TYPE_TASK) {
    struct task* task = cap->object;
    return task->process == process_from_capabilities(table) &&
           task->own_slots++ == 0;
  }
  return (cap->type == CAP_TYPE_VSPACE &&
          cap->object == process_from_capabilities(table)) ||
         (cap->type == CAP_TYPE_CNODE && cap->object == table);
}

static void own_slot_removed(struct capability_table* table,
                             const struct capability* cap) {
  struct process* proc = process_from_capabilities(table);
  if (cap->type == CAP_TYPE_TASK) {
    struct task* task = cap->object;
    if (task->process == proc && --task->own_slots == 0) {
      process_retain(proc);
    }
  } else if ((cap->type == CAP_TYPE_VSPACE && cap->object == proc) ||
             (cap->type == CAP_TYPE_CNODE && cap->object == table)) {
    process_retain(proc);
  }
}

enum access {
  ACCESS_LOOKUP,
  ACCESS_ACQUIRE,
  ACCESS_TAKE,
};

static int access_slot(struct capability_table* table, cap_ptr_t slot,
                       enum cap_type expected_type, uint8_t required_rights,
                       enum access access, struct capability* out_cap) {
  if (table == NULL || out_cap == NULL) {
    return SYS_ERR_INVALID_ARG;
  }
  bool irq = spin_lock_irqsave(&table->lock);
  struct capability* entry = find_slot(table, slot);
  int result = SYS_OK;
  if (entry == NULL || entry->type == CAP_TYPE_NONE ||
      entry->type == CAP_TYPE_RESERVED ||
      (expected_type != CAP_TYPE_NONE && entry->type != expected_type)) {
    result = SYS_ERR_INVALID_CAP;
  } else if ((entry->rights & required_rights) != required_rights) {
    result = SYS_ERR_RIGHTS;
  } else {
    *out_cap = *entry;
    if (access == ACCESS_ACQUIRE) {
      cap_retain(entry);
    } else if (access == ACCESS_TAKE) {
      own_slot_removed(table, entry);
      empty_slot(table, slot);
    }
  }
  spin_unlock_irqrestore(&table->lock, irq);
  return result;
}

int cap_table_lookup(struct capability_table* table, cap_ptr_t slot,
                     enum cap_type expected_type, uint8_t required_rights,
                     struct capability* out_cap) {
  return access_slot(table, slot, expected_type, required_rights, ACCESS_LOOKUP,
                     out_cap);
}

int cap_table_acquire(struct capability_table* table, cap_ptr_t slot,
                      enum cap_type expected_type, uint8_t required_rights,
                      struct capability* out_cap) {
  return access_slot(table, slot, expected_type, required_rights,
                     ACCESS_ACQUIRE, out_cap);
}

int cap_table_take(struct capability_table* table, cap_ptr_t slot,
                   enum cap_type expected_type, uint8_t required_rights,
                   struct capability* out_cap) {
  return access_slot(table, slot, expected_type, required_rights, ACCESS_TAKE,
                     out_cap);
}

void cap_release(const struct capability* cap) {
  if (cap->type == CAP_TYPE_CHANNEL) {
    channel_endpoint_release(cap->object);
  } else if (cap->type == CAP_TYPE_NOTIFICATION) {
    notification_release(cap->object);
  } else if (cap->type == CAP_TYPE_DMA_CONTEXT) {
    dma_ctx_release(cap->object);
  } else if (cap->type == CAP_TYPE_IRQ) {
    irq_release(cap->object);
  } else if (cap->type == CAP_TYPE_FRAME) {
    frame_release(cap->object);
  } else if (cap->type == CAP_TYPE_DMA_MAPPING) {
    dma_frame_release(cap->object);
  } else if (cap->type == CAP_TYPE_VSPACE) {
    process_release(cap->object);
  } else if (cap->type == CAP_TYPE_CNODE) {
    process_release(process_from_capabilities(cap->object));
  } else if (cap->type == CAP_TYPE_TASK) {
    task_release(cap->object);
  }
}

int cap_table_insert(struct capability_table* table, cap_ptr_t slot,
                     const struct capability* cap,
                     cap_ptr_t* out_assigned_slot) {
  if (table == NULL || cap == NULL) {
    return SYS_ERR_INVALID_ARG;
  }

  bool irq = spin_lock_irqsave(&table->lock);
  if (table->closed) {
    spin_unlock_irqrestore(&table->lock, irq);
    return SYS_ERR_INVALID_CAP;
  }

  cap_ptr_t target_slot = slot;
  int result = SYS_OK;
  if (slot == CAP_SLOT_ANY) {
    result = pick_slot(table, &target_slot);
  } else if (slot >= CAP_TABLE_MAX_SLOTS) {
    result = SYS_ERR_INVALID_ARG;
  } else {
    const struct capability* entry = find_slot(table, slot);
    if (entry == NULL) {
      result =
          add_block(table, (slot - CAP_TABLE_FIRST_SLOTS) / CAP_BLOCK_SLOTS);
    } else if (entry->type != CAP_TYPE_NONE) {
      result = SYS_ERR_ALREADY_MAPPED;
    }
  }
  if (result != SYS_OK) {
    spin_unlock_irqrestore(&table->lock, irq);
    return result;
  }

  fill_slot(table, target_slot, cap);
  bool release_process = own_slot_added(table, cap);
  if (out_assigned_slot != NULL) {
    *out_assigned_slot = target_slot;
  }

  spin_unlock_irqrestore(&table->lock, irq);
  if (release_process) {
    process_release(process_from_capabilities(table));
  }
  return SYS_OK;
}

int cap_table_reserve(struct capability_table* table, size_t count,
                      cap_ptr_t* out_slots) {
  if (table == NULL || (count != 0 && out_slots == NULL)) {
    return SYS_ERR_INVALID_ARG;
  }
  if (count == 0) {
    return SYS_OK;
  }

  bool irq = spin_lock_irqsave(&table->lock);
  if (table->closed) {
    spin_unlock_irqrestore(&table->lock, irq);
    return SYS_ERR_INVALID_CAP;
  }

  const struct capability reserved = {.type = CAP_TYPE_RESERVED};
  size_t done = 0;
  int result = SYS_OK;
  while (done < count) {
    cap_ptr_t slot;
    result = pick_slot(table, &slot);
    if (result != SYS_OK) {
      break;
    }
    fill_slot(table, slot, &reserved);
    out_slots[done++] = slot;
  }
  if (result != SYS_OK) {
    while (done != 0) {
      empty_slot(table, out_slots[--done]);
    }
  }
  spin_unlock_irqrestore(&table->lock, irq);
  return result;
}

void cap_table_unreserve(struct capability_table* table,
                         const cap_ptr_t* slots, size_t count) {
  if (table == NULL || slots == NULL || count == 0) {
    return;
  }
  bool irq = spin_lock_irqsave(&table->lock);
  for (size_t i = 0; i < count; ++i) {
    const struct capability* entry = find_slot(table, slots[i]);
    if (entry != NULL && entry->type == CAP_TYPE_RESERVED) {
      empty_slot(table, slots[i]);
    }
  }
  spin_unlock_irqrestore(&table->lock, irq);
}

int cap_table_commit(struct capability_table* table, const cap_ptr_t* slots,
                     const struct capability* caps, size_t count) {
  if (table == NULL || (count != 0 && (slots == NULL || caps == NULL))) {
    return SYS_ERR_INVALID_ARG;
  }
  if (count == 0) {
    return SYS_OK;
  }

  bool irq = spin_lock_irqsave(&table->lock);
  if (table->closed) {
    for (size_t i = 0; i < count; ++i) {
      const struct capability* entry = find_slot(table, slots[i]);
      if (entry != NULL && entry->type == CAP_TYPE_RESERVED) {
        empty_slot(table, slots[i]);
      }
    }
    spin_unlock_irqrestore(&table->lock, irq);
    return SYS_ERR_INVALID_CAP;
  }

  size_t release_process = 0;
  for (size_t i = 0; i < count; ++i) {
    *find_slot(table, slots[i]) = caps[i];
    if (own_slot_added(table, &caps[i])) {
      ++release_process;
    }
  }
  spin_unlock_irqrestore(&table->lock, irq);

  if (release_process != 0) {
    struct process* proc = process_from_capabilities(table);
    while (release_process != 0) {
      process_release(proc);
      --release_process;
    }
  }
  return SYS_OK;
}

int cap_table_copy(struct capability_table* src_table, cap_ptr_t src_slot,
                   struct capability_table* dest_table, cap_ptr_t dest_slot,
                   uint8_t rights_mask, cap_ptr_t* out_assigned_slot) {
  if (src_table == NULL || dest_table == NULL) {
    return SYS_ERR_INVALID_ARG;
  }

  struct capability cap;
  int result = cap_table_acquire(src_table, src_slot, CAP_TYPE_NONE, 0, &cap);
  if (result != SYS_OK) {
    return result;
  }
  if (cap.type == CAP_TYPE_CHANNEL) {
    cap_release(&cap);
    return SYS_ERR_UNSUPPORTED;
  }
  if (rights_mask != 0) {
    cap.rights &= rights_mask;
  }

  // The new slot takes over the reference.
  result = cap_table_insert(dest_table, dest_slot, &cap, out_assigned_slot);
  if (result != SYS_OK) {
    cap_release(&cap);
  }
  return result;
}

int cap_table_move(struct capability_table* src_table, cap_ptr_t src_slot,
                   struct capability_table* dest_table, cap_ptr_t dest_slot,
                   cap_ptr_t* out_assigned_slot) {
  struct capability cap;
  int result = cap_table_take(src_table, src_slot, CAP_TYPE_NONE, 0, &cap);
  if (result != SYS_OK) {
    return result;
  }
  // Before the new holder can use it.
  if (cap.type == CAP_TYPE_CHANNEL) {
    channel_endpoint_detach(cap.object);
  }
  result = cap_table_insert(dest_table, dest_slot, &cap, out_assigned_slot);
  // Another thread may have filled the slot meanwhile.
  if (result != SYS_OK &&
      cap_table_insert(src_table, src_slot, &cap, NULL) != SYS_OK) {
    cap_release(&cap);
  }
  return result;
}
