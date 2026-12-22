#include <proc/capabilities.h>

#include <common/memory.h>
#include <common/syscall.h>
#include <dma/dma.h>
#include <dma/frame.h>
#include <ipc/channel.h>
#include <ipc/notification.h>
#include <irq/irq.h>
#include <memory/frame.h>

void cap_table_init(struct capability_table* table) {
  if (table == NULL) {
    return;
  }

  spinlock_init(&table->lock);
  table->ref_count = 1;
  table->capacity = CAP_TABLE_INITIAL_CAPACITY;
  memory_set(table->slots, 0, sizeof(table->slots));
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
  if (slot >= table->capacity) {
    return SYS_ERR_INVALID_CAP;
  }

  bool irq = spin_lock_irqsave(&table->lock);
  struct capability* entry = &table->slots[slot];
  int result = SYS_OK;
  if (entry->type == CAP_TYPE_NONE ||
      (expected_type != CAP_TYPE_NONE && entry->type != expected_type)) {
    result = SYS_ERR_INVALID_CAP;
  } else if ((entry->rights & required_rights) != required_rights) {
    result = SYS_ERR_RIGHTS;
  } else {
    *out_cap = *entry;
    if (access == ACCESS_ACQUIRE) {
      cap_retain(entry);
    } else if (access == ACCESS_TAKE) {
      *entry = (struct capability){0};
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
  }
}

int cap_table_insert(struct capability_table* table, cap_ptr_t slot,
                     const struct capability* cap,
                     cap_ptr_t* out_assigned_slot) {
  if (table == NULL || cap == NULL) {
    return SYS_ERR_INVALID_ARG;
  }

  bool irq = spin_lock_irqsave(&table->lock);

  cap_ptr_t target_slot = slot;
  if (slot == CAP_SLOT_ANY) {
    bool found = false;
    // Don't assign slot 0 (reserved for null cap) if possible
    for (size_t i = 1; i < table->capacity; i++) {
      if (table->slots[i].type == CAP_TYPE_NONE) {
        target_slot = (cap_ptr_t)i;
        found = true;
        break;
      }
    }
    if (!found) {
      spin_unlock_irqrestore(&table->lock, irq);
      return SYS_ERR_NO_SLOT;
    }
  } else {
    if (target_slot >= table->capacity) {
      spin_unlock_irqrestore(&table->lock, irq);
      return SYS_ERR_INVALID_ARG;
    }
    if (table->slots[target_slot].type != CAP_TYPE_NONE) {
      spin_unlock_irqrestore(&table->lock, irq);
      return SYS_ERR_ALREADY_MAPPED;
    }
  }

  table->slots[target_slot] = *cap;
  if (out_assigned_slot != NULL) {
    *out_assigned_slot = target_slot;
  }

  spin_unlock_irqrestore(&table->lock, irq);
  return SYS_OK;
}

int cap_table_delete(struct capability_table* table, cap_ptr_t slot) {
  if (table == NULL || slot >= table->capacity) {
    return SYS_ERR_INVALID_ARG;
  }

  bool irq = spin_lock_irqsave(&table->lock);

  table->slots[slot].type = CAP_TYPE_NONE;
  table->slots[slot].rights = 0;
  table->slots[slot].badge = 0;
  table->slots[slot].object = NULL;

  spin_unlock_irqrestore(&table->lock, irq);
  return SYS_OK;
}

int cap_table_copy(struct capability_table* src_table, cap_ptr_t src_slot,
                   struct capability_table* dest_table, cap_ptr_t dest_slot,
                   uint8_t rights_mask, uint64_t badge,
                   cap_ptr_t* out_assigned_slot) {
  if (src_table == NULL || dest_table == NULL) {
    return SYS_ERR_INVALID_ARG;
  }

  struct capability cap;
  int result = cap_table_acquire(src_table, src_slot, CAP_TYPE_NONE, 0, &cap);
  if (result != SYS_OK) {
    return result;
  }
  if (rights_mask != 0) {
    cap.rights &= rights_mask;
  }
  if (badge != 0) {
    if (cap.type != CAP_TYPE_CHANNEL) {
      cap_release(&cap);
      return SYS_ERR_INVALID_ARG;
    }
    cap.badge = badge;
  }

  // The new slot takes over the reference.
  result = cap_table_insert(dest_table, dest_slot, &cap, out_assigned_slot);
  if (result != SYS_OK) {
    cap_release(&cap);
  }
  return result;
}
