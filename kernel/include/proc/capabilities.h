#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>
#include <sync/spinlock.h>

// The first slots are part of the table. The rest are in blocks of one page each,
// which only exist while they hold something.
#define CAP_TABLE_FIRST_SLOTS 64
#define CAP_TABLE_MAX_BLOCKS 128
#define CAP_BLOCK_SLOTS 168
#define CAP_BLOCK_WORDS ((CAP_BLOCK_SLOTS + 63) / 64)
#define CAP_TABLE_MAX_SLOTS                                                    \
  (CAP_TABLE_FIRST_SLOTS + CAP_TABLE_MAX_BLOCKS * CAP_BLOCK_SLOTS)

typedef uint32_t cap_ptr_t;

enum cap_type {
  CAP_TYPE_NONE = 0,
  CAP_TYPE_CHANNEL = 1,
  CAP_TYPE_ENDPOINT = 1,
  CAP_TYPE_TASK,
  CAP_TYPE_VSPACE,
  CAP_TYPE_FRAME,
  CAP_TYPE_CNODE,
  CAP_TYPE_DMA_CONTEXT,
  CAP_TYPE_DMA_MAPPING,
  CAP_TYPE_MEMORY_RANGE,
  CAP_TYPE_DEVICE_MEMORY,
  CAP_TYPE_PCI_HOST_BRIDGE,
  CAP_TYPE_NOTIFICATION,
  CAP_TYPE_IRQ_RANGE,
  CAP_TYPE_IRQ,
  CAP_TYPE_POWER,
  CAP_TYPE_RESERVED,  // Held by the kernel while receiving capabilities.
};

struct capability {
  enum cap_type type;
  uint8_t rights;
  uint64_t badge;
  void* object;
};

struct cap_block {
  uint64_t free[CAP_BLOCK_WORDS];  // A bit for each empty slot.
  struct capability slots[CAP_BLOCK_SLOTS];
};

// Part of a process, which pays for the blocks.
struct capability_table {
  struct spinlock lock;
  bool closed;          // Its process has ended, so nothing can be added.
  uint64_t first_free;  // Without slot 0, which is never picked.
  struct capability first_slots[CAP_TABLE_FIRST_SLOTS];
  // Blocks which exist and have empty slots.
  uint64_t blocks_with_free[CAP_TABLE_MAX_BLOCKS / 64];
  struct cap_block* blocks[CAP_TABLE_MAX_BLOCKS];
};

// Initialise a capability table.
void cap_table_init(struct capability_table* table);

// Release every capability and refuse new ones.
void cap_table_destroy(struct capability_table* table);

// Lookup a capability with required rights.
int cap_table_lookup(struct capability_table* table, cap_ptr_t slot,
                     enum cap_type expected_type, uint8_t required_rights,
                     struct capability* out_cap);

// As lookup, but also holds a reference to the object so that it stays valid if
// the slot is deleted. The caller must pass out_cap to cap_release().
int cap_table_acquire(struct capability_table* table, cap_ptr_t slot,
                      enum cap_type expected_type, uint8_t required_rights,
                      struct capability* out_cap);

// As lookup, but atomically empties the slot, so that only one caller obtains
// the capability. The caller takes over its reference to the object.
int cap_table_take(struct capability_table* table, cap_ptr_t slot,
                   enum cap_type expected_type, uint8_t required_rights,
                   struct capability* out_cap);

// Drop a capability's reference to its object. Does nothing for ranges and PCI
// host bridges, which are not counted.
void cap_release(const struct capability* cap);

// Insert a capability into a slot, or for CAP_SLOT_ANY, into the first empty one in
// the blocks which exist, if there is any. Fails with SYS_ERR_NO_MEM if the process
// cannot pay for another block.
// Takes over the capability's reference to its object if it succeeds. The caller
// must keep the table's process alive.
int cap_table_insert(struct capability_table* table, cap_ptr_t slot,
                     const struct capability* cap,
                     cap_ptr_t* out_assigned_slot);

// Reserve count empty slots atomically, so that filling them later cannot fail
// for lack of slots or memory. On failure nothing is reserved. The caller must
// pass the reserved slots to cap_table_commit() or cap_table_unreserve(), and
// keep the table's process alive until then.
int cap_table_reserve(struct capability_table* table, size_t count,
                      cap_ptr_t* out_slots);

// Fill slots obtained from cap_table_reserve(), taking over each capability's
// reference. Fails with SYS_ERR_INVALID_CAP if the table has been destroyed, in
// which case the reserved slots are released and the caller keeps its references.
int cap_table_commit(struct capability_table* table, const cap_ptr_t* slots,
                     const struct capability* caps, size_t count);

// Release slots obtained from cap_table_reserve() without filling them.
void cap_table_unreserve(struct capability_table* table,
                         const cap_ptr_t* slots, size_t count);

// Copy a capability to another table, or the same one. A nonzero mask removes
// rights. Channels cannot be copied.
int cap_table_copy(struct capability_table* src_table, cap_ptr_t src_slot,
                   struct capability_table* dest_table, cap_ptr_t dest_slot,
                   uint8_t rights_mask, cap_ptr_t* out_assigned_slot);

// Move a capability to another slot, in any table. It stays where it was if this
// fails, unless another thread has just filled that slot.
int cap_table_move(struct capability_table* src_table, cap_ptr_t src_slot,
                   struct capability_table* dest_table, cap_ptr_t dest_slot,
                   cap_ptr_t* out_assigned_slot);
