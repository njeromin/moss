#include <ipc/channel.h>

#include <arch/memory/layout.h>
#include <arch/memory/paging.h>
#include <common/memory.h>
#include <memory/budget.h>
#include <memory/pmm.h>
#include <memory/user_copy.h>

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
  wait_wake_all(&ep->waiters, UINT32_MAX, SYS_ERR_INVALID_CAP, 0);
  struct channel_endpoint* peer = peer_of(ep);
  bool last = !is_open(peer);
  if (!last) {
    peer->signals &= ~SIGNAL_WRITABLE;
    raise_signals(peer, SIGNAL_PEER_CLOSED);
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

int channel_write(struct channel_endpoint* ep, struct user_space* space,
                  virt_addr_t user_data, size_t data_len,
                  struct capability* transferred_caps, size_t num_caps) {
  if (ep == NULL || data_len > CHANNEL_MAX_MESSAGE_BYTES ||
      num_caps > CHANNEL_MAX_MESSAGE_CAPS ||
      (num_caps > 0 && transferred_caps == NULL)) {
    return SYS_ERR_INVALID_ARG;
  }

  struct channel_endpoint* peer = peer_of(ep);
  for (size_t i = 0; i < num_caps; ++i) {
    // The unread message would keep the end which it is queued on open forever.
    if (transferred_caps[i].type == CAP_TYPE_CHANNEL &&
        transferred_caps[i].object == peer) {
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
  for (size_t i = 0; i < num_caps; i++) {
    msg->caps[i] = transferred_caps[i];
  }

  struct channel* channel = ep->channel;
  bool irq = spin_lock_irqsave(&channel->lock);
  int result = !is_open(peer) ? SYS_ERR_PEER_CLOSED
               : peer->message_count >= CHANNEL_MAX_QUEUE_DEPTH
                   ? SYS_ERR_WOULD_BLOCK
                   : SYS_OK;
  if (result == SYS_OK) {
    if (peer->msg_tail != NULL) {
      peer->msg_tail->next = msg;
    } else {
      peer->msg_head = msg;
    }
    peer->msg_tail = msg;
    if (++peer->message_count == CHANNEL_MAX_QUEUE_DEPTH) {
      ep->signals &= ~SIGNAL_WRITABLE;
    }
    raise_signals(peer, SIGNAL_READABLE);
  }
  spin_unlock_irqrestore(&channel->lock, irq);

  if (result != SYS_OK) {
    free_message(msg);
  }
  return result;
}

int channel_read(struct channel_endpoint* ep, struct user_space* space,
                 virt_addr_t user_buf, size_t max_buf_len,
                 size_t* out_actual_len, struct capability* out_caps,
                 size_t max_caps, size_t* out_actual_caps) {
  if (ep == NULL || out_actual_len == NULL || out_actual_caps == NULL ||
      (max_caps > 0 && out_caps == NULL)) {
    return SYS_ERR_INVALID_ARG;
  }

  struct channel* channel = ep->channel;
  struct channel_endpoint* peer = peer_of(ep);
  bool irq = spin_lock_irqsave(&channel->lock);
  struct channel_message* msg = ep->msg_head;
  if (msg == NULL) {
    int result = is_open(peer) ? SYS_ERR_WOULD_BLOCK : SYS_ERR_PEER_CLOSED;
    spin_unlock_irqrestore(&channel->lock, irq);
    return result;
  }
  *out_actual_len = msg->num_bytes;
  *out_actual_caps = msg->num_caps;
  if (msg->num_bytes > max_buf_len || msg->num_caps > max_caps) {
    spin_unlock_irqrestore(&channel->lock, irq);
    return SYS_ERR_BUFFER_TOO_SMALL;
  }
  if (!copy_to_user(space, user_buf, msg->data, msg->num_bytes)) {
    spin_unlock_irqrestore(&channel->lock, irq);
    return SYS_ERR_INVALID_ARG;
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

  for (size_t i = 0; i < msg->num_caps; i++) {
    out_caps[i] = msg->caps[i];
  }
  free_message(msg);
  return SYS_OK;
}

static void release_waited(void* object) {
  channel_endpoint_release(object);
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
