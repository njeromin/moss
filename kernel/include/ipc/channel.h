#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/syscall.h>
#include <memory/user_space.h>
#include <sync/spinlock.h>
#include <ipc/notification.h>
#include <proc/capabilities.h>
#include <sched/wait.h>

#define CHANNEL_MAX_QUEUE_DEPTH 64
#define CHANNEL_INLINE_MESSAGE_BYTES 256

struct channel;
struct process;
struct task;

struct channel_message {
  struct memory_budget* budget;  // Of the sender.
  struct channel_message* next;
  size_t num_bytes;
  size_t num_caps;
  struct capability caps[CHANNEL_MAX_MESSAGE_CAPS];
  bool is_external;
  uint8_t* data;
};

struct channel_endpoint {
  struct channel* channel;
  // The capability to this end, and system calls which are using it. It closes when
  // there are none left.
  size_t references;
  uint32_t signals;
  // Received messages.
  size_t message_count;
  struct channel_message* msg_head;
  struct channel_message* msg_tail;
  struct wait_queue waiters;
  // Waiting for replies to calls. Each waits for its call's ID as the signals.
  struct wait_queue callers;
  uint32_t next_call;
  bool has_called;
  // Told about bound_signals by setting bound_bits. NULL if not bound.
  struct notification* notification;
  uint32_t bound_signals;
  uint64_t bound_bits;
};

// Both ends share a lock and are freed together, so either end may be used
// whenever the other is open. The lock is taken before that of a user space.
struct channel {
  struct memory_budget* budget;
  struct spinlock lock;
  struct channel_endpoint ends[2];
};

// Subsystem initialisation
int init_channels(void);

// Create an interconnected endpoint pair. The caller owns a reference to each.
int channel_create_pair(struct memory_budget* budget,
                        struct channel_endpoint** out_ep0,
                        struct channel_endpoint** out_ep1);

void channel_endpoint_retain(struct channel_endpoint* ep);
// Dropping the last reference closes the endpoint: it signals SIGNAL_PEER_CLOSED
// to its peer and discards unread messages.
void channel_endpoint_release(struct channel_endpoint* ep);
// Remove everything which the previous holder left on an endpoint: its binding, and
// threads which are waiting. For when its capability changes hands.
void channel_endpoint_detach(struct channel_endpoint* ep);

// Write message and transfer capabilities to peer. The capabilities still belong
// to the caller if this fails. The data is at an address in the given space,
// whose process pays for the message until it is read.
// An end of a channel cannot be sent to itself.
int channel_write(struct channel_endpoint* ep, struct user_space* space,
                  virt_addr_t user_data, size_t data_len,
                  struct capability* transferred_caps, size_t num_caps);

// Send a request and block the current task until the reply arrives, which only
// returns if it fails before that. The capabilities still belong to the caller then.
// Otherwise this takes over the caller's reference to the endpoint.
int channel_call(struct channel_endpoint* ep, struct task* task,
                 const struct channel_call* call, struct capability* caps,
                 uint64_t timeout_ns);

// Put received capabilities in a process's table, and their slots at an address in
// its memory. Those which do not fit in the table are lost.
void channel_receive_caps(struct process* proc, const struct capability* caps,
                          size_t count, virt_addr_t user_slots);

// Read message and retrieve transferred capabilities. The buffer is at an address
// in the given space. The message stays queued if this fails.
int channel_read(struct channel_endpoint* ep, struct user_space* space,
                 virt_addr_t user_buf, size_t max_buf_len,
                 size_t* out_actual_len, struct capability* out_caps,
                 size_t max_caps, size_t* out_actual_caps);

// Wait for signals on an endpoint. If it returns, the caller still owns its
// reference. If it blocks instead, it drops the reference and the system call
// returns when the task is woken.
int channel_wait_one(struct channel_endpoint* ep, uint32_t interested_signals,
                     uint64_t timeout_ns, uint32_t* out_observed_signals);

// Set bits in a notification each time one of these signals is raised, and now if
// one is already active. Replaces any previous binding; a NULL notification only
// removes it. Takes its own reference to the notification.
void channel_bind(struct channel_endpoint* ep, uint32_t signals,
                  struct notification* notification, uint64_t bits);
