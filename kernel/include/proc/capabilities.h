#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>
#include <sync/spinlock.h>

#define CAP_TABLE_INITIAL_CAPACITY 64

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
};

struct capability {
  enum cap_type type;
  uint8_t rights;
  uint64_t badge;
  void* object;
};

struct capability_table {
  struct spinlock lock;
  bool closed;  // Its process has ended, so nothing can be added.
  size_t capacity;
  struct capability slots[CAP_TABLE_INITIAL_CAPACITY];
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

// Insert a capability into a slot (or find first free slot if slot == CAP_SLOT_ANY).
// Takes over the capability's reference to its object if it succeeds. The caller
// must keep the table's process alive.
int cap_table_insert(struct capability_table* table, cap_ptr_t slot,
                     const struct capability* cap,
                     cap_ptr_t* out_assigned_slot);

// Copy capability from src to dest table. A nonzero badge replaces the original
// for channels only; other types use the badge for kernel data, such as the
// size of a memory range, so changing it is rejected.
int cap_table_copy(struct capability_table* src_table, cap_ptr_t src_slot,
                   struct capability_table* dest_table, cap_ptr_t dest_slot,
                   uint8_t rights_mask, uint64_t badge,
                   cap_ptr_t* out_assigned_slot);
