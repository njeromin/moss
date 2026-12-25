#include <ipc/channel.h>

#include <arch/memory/layout.h>
#include <arch/memory/paging.h>
#include <common/memory.h>
#include <memory/budget.h>
#include <memory/pmm.h>
#include <memory/user_copy.h>
#include <proc/process.h>
#include <proc/task.h>

static struct budget_cache channel_cache;
static struct budget_cache message_cache;

int init_channels(void) {
  int err = budget_cache_init(&channel_cache, sizeof(struct channel));
  if (err != 0) {
    return err;
  }
  return budget_cache_init(&message_cache, sizeof(struct channel_message) +
                                               CHANNEL_INLINE_MESSAGE_BYTES);
}

static struct channel_endpoint* peer_of(struct channel_endpoint* ep) {
  struct channel* channel = ep->channel;
  return ep == &channel->ends[0] ? &channel->ends[1] : &channel->ends[0];
}

static bool is_open(const struct channel_endpoint* ep) {
  return ep->references != 0;
}

// Free a message's memory, but not the capabilities in it.
static void free_message(struct channel_message* msg) {
  if (msg->is_external) {
    budget_pmm_free(msg->budget, arch_virt_to_phys((virt_addr_t)msg->data), 1);
  }
  budget_free(msg->budget, &message_cache, msg);
}

// Report signals which have just become active. Call with the channel locked.
static void raise_signals(struct channel_endpoint* ep, uint32_t signals) {
  ep->signals |= signals;
  wait_wake_all(&ep->waiters, signals, SYS_OK, ep->signals);
  if (ep->notification != NULL && (ep->bound_signals & signals)) {
    notification_signal(ep->notification, ep->bound_bits);
  }
}

int channel_create_pair(struct memory_budget* budget,
                        struct channel_endpoint** out_ep0,
                        struct channel_endpoint** out_ep1) {
  if (out_ep0 == NULL || out_ep1 == NULL) {
    return SYS_ERR_INVALID_ARG;
  }
  struct channel* channel = budget_zalloc(budget, &channel_cache);
  if (channel == NULL) {
    return SYS_ERR_NO_MEM;
  }
  channel->budget = budget;
  spinlock_init(&channel->lock);
  for (size_t i = 0; i < 2; ++i) {
    channel->ends[i].channel = channel;
    channel->ends[i].references = 1;
    channel->ends[i].signals = SIGNAL_WRITABLE;
  }
  *out_ep0 = &channel->ends[0];
  *out_ep1 = &channel->ends[1];
  return SYS_OK;
}

void channel_endpoint_retain(struct channel_endpoint* ep) {
  bool irq = spin_lock_irqsave(&ep->channel->lock);
  ++ep->references;
  spin_unlock_irqrestore(&ep->channel->lock, irq);
}

// End waits by threads which can no longer use this end.
static void wake_holders(struct channel_endpoint* ep) {
  wait_wake_all(&ep->waiters, UINT32_MAX, SYS_ERR_INVALID_CAP, 0);
  wait_wake_all(&ep->callers, UINT32_MAX, SYS_ERR_INVALID_CAP, 0);
}

void channel_endpoint_detach(struct channel_endpoint* ep) {
  bool irq = spin_lock_irqsave(&ep->channel->lock);
  struct notification* notification = ep->notification;
  ep->notification = NULL;
  wake_holders(ep);
  spin_unlock_irqrestore(&ep->channel->lock, irq);
  if (notification != NULL) {
    notification_release(notification);
  }
}

// Drop a reference. If it was the last, close the endpoint and return its unread
// messages, which the caller must discard.
static struct channel_message* drop_reference(struct channel_endpoint* ep) {
  struct channel* channel = ep->channel;
  bool irq = spin_lock_irqsave(&channel->lock);
  if (--ep->references != 0) {
    spin_unlock_irqrestore(&channel->lock, irq);
    return NULL;
  }
  struct channel_message* messages = ep->msg_head;
  struct notification* notification = ep->notification;
  // Other threads may still be waiting on a capability which has been deleted.
  wake_holders(ep);
  struct channel_endpoint* peer = peer_of(ep);
  bool last = !is_open(peer);
  if (!last) {
    peer->signals &= ~SIGNAL_WRITABLE;
    raise_signals(peer, SIGNAL_PEER_CLOSED);
    wait_wake_all(&peer->callers, UINT32_MAX, SYS_ERR_PEER_CLOSED, 0);
  }
  spin_unlock_irqrestore(&channel->lock, irq);

  if (notification != NULL) {
    notification_release(notification);
  }
  if (last) {
    budget_free(channel->budget, &channel_cache, channel);
  }
  return messages;
}

void channel_endpoint_release(struct channel_endpoint* ep) {
  // Unread messages may hold the last reference to other endpoints, which have
  // messages of their own. Collect them in a list, since a process could build a
  // chain long enough for recursion to overflow the kernel stack.
  struct channel_message* messages = drop_reference(ep);
  while (messages != NULL) {
    struct channel_message* msg = messages;
    messages = msg->next;
    for (size_t i = 0; i < msg->num_caps; ++i) {
      struct capability* cap = &msg->caps[i];
      if (cap->type == CAP_TYPE_CHANNEL) {
        struct channel_message* more = drop_reference(cap->object);
        while (more != NULL) {
          struct channel_message* next = more->next;
          more->next = messages;
          messages = more;
          more = next;
        }
      } else {
        cap_release(cap);
      }
    }
    free_message(msg);
  }
}

// Create a message with the sender's data, which its process pays for.
static int create_message(struct channel_endpoint* peer,
                          struct user_space* space, virt_addr_t user_data,
                          size_t data_len, const struct capability* caps,
                          size_t num_caps, struct channel_message** out) {
  if (data_len > CHANNEL_MAX_MESSAGE_BYTES ||
      num_caps > CHANNEL_MAX_MESSAGE_CAPS) {
    return SYS_ERR_INVALID_ARG;
  }
  for (size_t i = 0; i < num_caps; ++i) {
    // The unread message would keep the end which it is queued on open forever.
    if (caps[i].type == CAP_TYPE_CHANNEL && caps[i].object == peer) {
      return SYS_ERR_INVALID_ARG;
    }
  }

  struct memory_budget* budget = space->vmm.budget;
  struct channel_message* msg = budget_zalloc(budget, &message_cache);
  if (msg == NULL) {
    return SYS_ERR_NO_MEM;
  }
  msg->budget = budget;
  if (data_len > 0) {
    if (data_len <= CHANNEL_INLINE_MESSAGE_BYTES) {
      msg->data = (uint8_t*)(msg + 1);
    } else {
      uintptr_t phys = 0;
      if (budget_pmm_alloc(budget, 1, &phys) != PMM_OK) {
        free_message(msg);
        return SYS_ERR_NO_MEM;
      }
      msg->data = (uint8_t*)arch_phys_to_virt(phys);
      msg->is_external = true;
    }
    if (!copy_from_user(space, msg->data, user_data, data_len)) {
      free_message(msg);
      return SYS_ERR_INVALID_ARG;
    }
    msg->num_bytes = data_len;
  }
  msg->num_caps = num_caps;
  for (size_t i = 0; i < num_caps; ++i) {
    msg->caps[i] = caps[i];
  }
  *out = msg;
  return SYS_OK;
}

// Queue a message at an end, if it is open and has room. Call with the channel
// locked.
static int enqueue(struct channel_endpoint* ep, struct channel_message* msg) {
  if (!is_open(ep)) {
    return SYS_ERR_PEER_CLOSED;
  }
  if (ep->message_count >= CHANNEL_MAX_QUEUE_DEPTH) {
    return SYS_ERR_WOULD_BLOCK;
  }
  if (ep->msg_tail != NULL) {
    ep->msg_tail->next = msg;
  } else {
    ep->msg_head = msg;
  }
  ep->msg_tail = msg;
  if (++ep->message_count == CHANNEL_MAX_QUEUE_DEPTH) {
    peer_of(ep)->signals &= ~SIGNAL_WRITABLE;
  }
  raise_signals(ep, SIGNAL_READABLE);
  return SYS_OK;
}

static void discard_message(struct channel_message* msg) {
  for (size_t i = 0; i < msg->num_caps; ++i) {
    cap_release(&msg->caps[i]);
  }
  free_message(msg);
}

// Hand a reply straight to the task which called, and let it continue. It has been
// claimed, so it cannot run or exit meanwhile.
static void deliver_reply(struct task* task, struct channel_message* msg) {
  const struct channel_call* call = &task->call;
  struct process* proc = task->process;
  uint64_t sizes = msg->num_bytes | ((uint64_t)msg->num_caps << 32);
  cap_ptr_t slots[CHANNEL_MAX_MESSAGE_CAPS] = {0};
  size_t reserved = 0;
  int result = SYS_OK;
  if (msg->num_bytes > call->reply_capacity ||
      msg->num_caps > call->reply_cap_capacity) {
    result = SYS_ERR_BUFFER_TOO_SMALL;
  } else if (msg->num_caps != 0) {
    result = cap_table_reserve(&proc->capabilities, msg->num_caps, slots);
    if (result == SYS_OK) {
      reserved = msg->num_caps;
    }
  }
  if (result == SYS_OK &&
      (!copy_to_user(&proc->memory_space, (virt_addr_t)call->reply, msg->data,
                     msg->num_bytes) ||
       (reserved != 0 &&
        !copy_to_user(&proc->memory_space, (virt_addr_t)call->reply_caps, slots,
                      reserved * sizeof(slots[0]))))) {
    result = SYS_ERR_INVALID_ARG;
  }
  if (result == SYS_OK && reserved != 0) {
    for (size_t i = 0; i < reserved; ++i) {
      if (msg->caps[i].type == CAP_TYPE_CHANNEL) {
        channel_endpoint_detach(msg->caps[i].object);
      }
    }
    result = cap_table_commit(&proc->capabilities, slots, msg->caps, reserved);
    reserved = 0;
  }
  if (result == SYS_OK) {
    free_message(msg);
  } else {
    if (reserved != 0) {
      cap_table_unreserve(&proc->capabilities, slots, reserved);
    }
    discard_message(msg);
  }
  wait_resume(task, result, sizes);
}

int channel_write(struct channel_endpoint* ep, struct user_space* space,
                  virt_addr_t user_data, size_t data_len,
                  struct capability* transferred_caps, size_t num_caps) {
  struct channel_endpoint* peer = peer_of(ep);
  struct channel_message* msg;
  int result = create_message(peer, space, user_data, data_len,
                              transferred_caps, num_caps, &msg);
  if (result != SYS_OK) {
    return result;
  }
  uint32_t id = 0;
  if (data_len >= sizeof(id)) {
    memory_copy(&id, msg->data, sizeof(id));
  }

  struct channel* channel = ep->channel;
  struct task* caller = NULL;
  bool irq = spin_lock_irqsave(&channel->lock);
  // Requests with such an ID come from channel_call, so this is not one.
  bool is_reply =
      is_open(peer) && peer->has_called && (id & CHANNEL_CALL_ID) != 0;
  if (is_reply) {
    caller = wait_claim(&peer->callers, id);
  } else {
    result = enqueue(peer, msg);
  }
  spin_unlock_irqrestore(&channel->lock, irq);

  if (caller != NULL) {
    deliver_reply(caller, msg);
  } else if (is_reply) {
    discard_message(msg);  // The caller has stopped waiting.
  } else if (result != SYS_OK) {
    free_message(msg);
  }
  return result;
}

static void release_waited(void* object) {
  channel_endpoint_release(object);
}

int channel_call(struct channel_endpoint* ep, struct task* task,
                 const struct channel_call* call, struct capability* caps,
                 uint64_t timeout_ns) {
  struct user_space* space = &task->process->memory_space;
  task->call = *call;
  if (task->call.reply_capacity > CHANNEL_MAX_MESSAGE_BYTES) {
    task->call.reply_capacity = CHANNEL_MAX_MESSAGE_BYTES;
  }
  if (task->call.reply_cap_capacity > CHANNEL_MAX_MESSAGE_CAPS) {
    task->call.reply_cap_capacity = CHANNEL_MAX_MESSAGE_CAPS;
  }
  uint32_t id;
  // Check the buffers before sending, as the reply cannot be asked for again.
  if (call->request_size < sizeof(id) ||
      !user_is_writable(space, (virt_addr_t)task->call.reply,
                        task->call.reply_capacity) ||
      !user_is_writable(space, (virt_addr_t)task->call.reply_caps,
                        task->call.reply_cap_capacity * sizeof(cap_ptr_t))) {
    return SYS_ERR_INVALID_ARG;
  }
  struct channel_endpoint* peer = peer_of(ep);
  struct channel_message* msg;
  int result =
      create_message(peer, space, (virt_addr_t)call->request,
                     call->request_size, caps, call->request_cap_count, &msg);
  if (result != SYS_OK) {
    return result;
  }

  struct channel* channel = ep->channel;
  bool irq = spin_lock_irqsave(&channel->lock);
  id = CHANNEL_CALL_ID | ep->next_call;
  memory_copy(msg->data, &id, sizeof(id));
  result = enqueue(peer, msg);
  if (result == SYS_OK) {
    ++ep->next_call;
    ep->has_called = true;
    wait_block(&ep->callers, id, timeout_ns, &channel->lock, release_waited,
               ep);
  }
  spin_unlock_irqrestore(&channel->lock, irq);
  free_message(msg);
  return result;
}

int channel_read(struct channel_endpoint* ep, struct process* proc,
                 virt_addr_t user_buf, size_t max_buf_len,
                 size_t* out_actual_len, virt_addr_t user_caps_out,
                 size_t max_caps, size_t* out_actual_caps) {
  if (ep == NULL || proc == NULL || out_actual_len == NULL ||
      out_actual_caps == NULL) {
    return SYS_ERR_INVALID_ARG;
  }

  struct channel* channel = ep->channel;
  struct channel_endpoint* peer = peer_of(ep);
  cap_ptr_t reserved_slots[CHANNEL_MAX_MESSAGE_CAPS];
  size_t reserved = 0;
  int result = SYS_OK;

  for (;;) {
    bool irq = spin_lock_irqsave(&channel->lock);
    struct channel_message* msg = ep->msg_head;
    if (msg == NULL) {
      result = is_open(peer) ? SYS_ERR_WOULD_BLOCK : SYS_ERR_PEER_CLOSED;
      spin_unlock_irqrestore(&channel->lock, irq);
      break;
    }
    *out_actual_len = msg->num_bytes;
    *out_actual_caps = msg->num_caps;
    if (msg->num_bytes > max_buf_len || msg->num_caps > max_caps) {
      result = SYS_ERR_BUFFER_TOO_SMALL;
      spin_unlock_irqrestore(&channel->lock, irq);
      break;
    }
    size_t needed = msg->num_caps;
    if (needed > reserved) {
      // Reserve slots without holding channel->lock (table->lock precedes it).
      spin_unlock_irqrestore(&channel->lock, irq);
      result = cap_table_reserve(&proc->capabilities, needed - reserved,
                                 reserved_slots + reserved);
      if (result != SYS_OK) {
        break;
      }
      reserved = needed;
      continue;
    }
    if (!copy_to_user(&proc->memory_space, user_buf, msg->data,
                      msg->num_bytes) ||
        (needed != 0 &&
         !copy_to_user(&proc->memory_space, user_caps_out, reserved_slots,
                       needed * sizeof(reserved_slots[0])))) {
      result = SYS_ERR_INVALID_ARG;
      spin_unlock_irqrestore(&channel->lock, irq);
      break;
    }

    ep->msg_head = msg->next;
    if (ep->msg_head == NULL) {
      ep->msg_tail = NULL;
      ep->signals &= ~SIGNAL_READABLE;
    }
    if (ep->message_count-- == CHANNEL_MAX_QUEUE_DEPTH && is_open(peer)) {
      raise_signals(peer, SIGNAL_WRITABLE);
    }
    spin_unlock_irqrestore(&channel->lock, irq);

    if (reserved > needed) {
      cap_table_unreserve(&proc->capabilities, reserved_slots + needed,
                          reserved - needed);
    }
    if (needed != 0) {
      for (size_t i = 0; i < needed; ++i) {
        if (msg->caps[i].type == CAP_TYPE_CHANNEL) {
          channel_endpoint_detach(msg->caps[i].object);
        }
      }
      result = cap_table_commit(&proc->capabilities, reserved_slots, msg->caps,
                                needed);
      if (result != SYS_OK) {
        discard_message(msg);
        return result;
      }
    }
    free_message(msg);
    return SYS_OK;
  }

  if (reserved != 0) {
    cap_table_unreserve(&proc->capabilities, reserved_slots, reserved);
  }
  return result;
}

int channel_wait_one(struct channel_endpoint* ep, uint32_t interested_signals,
                     uint64_t timeout_ns, uint32_t* out_observed_signals) {
  uint32_t signals = interested_signals | SIGNAL_PEER_CLOSED;
  bool irq = spin_lock_irqsave(&ep->channel->lock);
  bool active = (ep->signals & signals) != 0;
  if (!active && timeout_ns != 0) {
    wait_block(&ep->waiters, signals, timeout_ns, &ep->channel->lock,
               release_waited, ep);
  }
  *out_observed_signals = ep->signals;
  spin_unlock_irqrestore(&ep->channel->lock, irq);
  return active ? SYS_OK : SYS_ERR_TIMED_OUT;
}

void channel_bind(struct channel_endpoint* ep, uint32_t signals,
                  struct notification* notification, uint64_t bits) {
  if (notification != NULL) {
    notification_retain(notification);
  }
  bool irq = spin_lock_irqsave(&ep->channel->lock);
  struct notification* previous = ep->notification;
  ep->notification = notification;
  ep->bound_signals = signals;
  ep->bound_bits = bits;
  if (notification != NULL && (ep->signals & signals)) {
    notification_signal(notification, bits);
  }
  spin_unlock_irqrestore(&ep->channel->lock, irq);
  if (previous != NULL) {
    notification_release(previous);
  }
}
