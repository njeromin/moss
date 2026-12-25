#include "ipc_test.h"

#include <stdbool.h>
#include <stdint.h>
#include <syscall.h>
#include "limits_test.h"

#define MILLISECOND 1000000ULL
#define BIT_DONE 1
#define BIT_FAST 2
#define BIT_SLOW 4
#define ROUNDS 2000
#define SPURIOUS_TIMEOUT 20000
#define NESTED_CHANNELS 400
#define CALLERS 8
#define CALLS 200
#define UNUSED_SLOT 60

// Capabilities shared with the threads, which use the same table.
static uint32_t ping;
static uint32_t pong;
static uint32_t end;
static uint32_t peer;
static volatile int thread_result;

static bool start_thread(void (*entry)(uintptr_t), uintptr_t arg) {
  uint32_t task;
  bool started = sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)entry, arg,
                                 CAP_SLOT_ANY, &task) == SYS_OK &&
                 sys_task_start(task, 0) == SYS_OK &&
                 // A task must not be scheduled twice.
                 sys_task_start(task, 0) == SYS_ERR_INVALID_ARG;
  return started && sys_cap_delete(task) == SYS_OK;
}

static bool create_notifications(void) {
  return sys_notification_create(CAP_SLOT_ANY, &ping) == SYS_OK &&
         sys_notification_create(CAP_SLOT_ANY, &pong) == SYS_OK;
}

static void delete_notifications(void) {
  sys_cap_delete(ping);
  sys_cap_delete(pong);
}

static bool create_channel(uint32_t* a, uint32_t* b) {
  return sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, a, b) == SYS_OK;
}

static bool pending(uint32_t notification, uint64_t expected) {
  uint64_t bits;
  int err = sys_notification_wait(notification, 0, &bits);
  return bits == expected && err == (expected ? SYS_OK : SYS_ERR_TIMED_OUT);
}

// Bits merge until they are collected.
static int test_bits(void) {
  uint32_t receive_only;
  if (!create_notifications() || !pending(ping, 0) ||
      sys_notification_signal(ping, 1) != SYS_OK ||
      sys_notification_signal(ping, 1ULL << 63) != SYS_OK ||
      sys_notification_signal(ping, 0) != SYS_ERR_INVALID_ARG ||
      !pending(ping, 1 | 1ULL << 63) || !pending(ping, 0)) {
    return 1;
  }
  if (sys_cap_copy(ping, CAP_SLOT_CNODE, CAP_SLOT_ANY, 1, &receive_only) !=
          SYS_OK ||
      sys_notification_signal(receive_only, 1) != SYS_ERR_RIGHTS) {
    return 2;
  }
  sys_cap_delete(receive_only);
  delete_notifications();
  return 0;
}

static void sleep_then_signal(uintptr_t bit) {
  uint32_t never;
  uint64_t bits;
  if (sys_notification_create(CAP_SLOT_ANY, &never) == SYS_OK &&
      sys_notification_wait(never, (bit == BIT_FAST ? 10 : 60) * MILLISECOND,
                            &bits) == SYS_ERR_TIMED_OUT &&
      bits == 0) {
    sys_notification_signal(ping, bit);
  }
  sys_cap_delete(never);
  sys_exit(0);
}

// The shorter timeout must end first, although it starts second.
static int test_timeouts(void) {
  uint64_t bits;
  uint32_t observed;
  if (!create_notifications() || !start_thread(sleep_then_signal, BIT_SLOW) ||
      !start_thread(sleep_then_signal, BIT_FAST) ||
      sys_notification_wait(ping, TIMEOUT_FOREVER, &bits) != SYS_OK ||
      bits != BIT_FAST ||
      sys_notification_wait(ping, TIMEOUT_FOREVER, &bits) != SYS_OK ||
      bits != BIT_SLOW) {
    return 3;
  }
  delete_notifications();
  if (!create_channel(&end, &peer) ||
      sys_object_wait_one(end, SIGNAL_READABLE, MILLISECOND, &observed) !=
          SYS_ERR_TIMED_OUT) {
    return 4;
  }
  sys_cap_delete(end);
  sys_cap_delete(peer);
  return 0;
}

static void answer_pings(uintptr_t timeout) {
  uint64_t bits;
  for (int i = 0; i < ROUNDS; ++i) {
    int err;
    do {
      err = sys_notification_wait(ping, timeout, &bits);
    } while (err == SYS_ERR_TIMED_OUT);
    if (err != SYS_OK || bits != 1) {
      thread_result = err;
      break;
    }
    sys_notification_signal(pong, 1);
  }
  sys_exit(0);
}

// Threads which keep blocking and waking each other, normally on different CPUs.
// Losing a wakeup hangs the test. The short timeout races against the signal.
static int test_wakeups(void) {
  const uint64_t timeouts[] = {TIMEOUT_FOREVER, SPURIOUS_TIMEOUT};
  for (int i = 0; i < 2; ++i) {
    thread_result = SYS_OK;
    if (!create_notifications() || !start_thread(answer_pings, timeouts[i])) {
      return 5;
    }
    for (int round = 0; round < ROUNDS; ++round) {
      uint64_t bits;
      sys_notification_signal(ping, 1);
      if (sys_notification_wait(pong, 5000 * MILLISECOND, &bits) != SYS_OK ||
          bits != 1 || thread_result != SYS_OK) {
        return 6;
      }
    }
    delete_notifications();
  }
  return 0;
}

static void echo_messages(uintptr_t arg) {
  // The next test reuses the variable while this thread is still finishing.
  uint32_t channel = (uint32_t)arg;
  int value;
  size_t length;
  size_t count;
  uint32_t observed;
  while (sys_object_wait_one(channel, SIGNAL_READABLE, TIMEOUT_FOREVER,
                             &observed) == SYS_OK &&
         sys_channel_read(channel, &value, sizeof(value), &length, NULL, 0,
                          &count) == SYS_OK) {
    sys_channel_write(channel, &value, sizeof(value), NULL, 0);
  }
  sys_cap_delete(channel);
  sys_exit(0);
}

static int test_channel_wakeups(void) {
  uint32_t observed;
  if (!create_channel(&end, &peer) || !start_thread(echo_messages, peer)) {
    return 7;
  }
  for (int i = 0; i < ROUNDS; ++i) {
    int value = -1;
    size_t length;
    size_t count;
    if (sys_channel_write(end, &i, sizeof(i), NULL, 0) != SYS_OK ||
        sys_object_wait_one(end, SIGNAL_READABLE, TIMEOUT_FOREVER, &observed) !=
            SYS_OK ||
        sys_channel_read(end, &value, sizeof(value), &length, NULL, 0,
                         &count) != SYS_OK ||
        value != i) {
      return 8;
    }
  }
  sys_cap_delete(end);
  return 0;
}

static int test_binding(void) {
  size_t length;
  size_t count;
  if (!create_notifications() || !create_channel(&end, &peer) ||
      sys_channel_bind(end, SIGNAL_READABLE, ping, 0) != SYS_ERR_INVALID_ARG ||
      sys_channel_bind(end, 0, ping, 1) != SYS_ERR_INVALID_ARG ||
      sys_channel_bind(end, SIGNAL_READABLE, peer, 1) != SYS_ERR_INVALID_CAP) {
    return 9;
  }
  // A message which arrived before binding is reported, as is each later one.
  if (sys_channel_write(peer, NULL, 0, NULL, 0) != SYS_OK ||
      sys_channel_bind(end, SIGNAL_READABLE, ping, 2) != SYS_OK ||
      !pending(ping, 2) ||
      sys_channel_write(peer, NULL, 0, NULL, 0) != SYS_OK ||
      !pending(ping, 2)) {
    return 10;
  }
  // Rebinding moves the reports, and unbinding stops them.
  if (sys_channel_bind(end, SIGNAL_READABLE, pong, 4) != SYS_OK ||
      sys_channel_write(peer, NULL, 0, NULL, 0) != SYS_OK ||
      !pending(ping, 0) || !pending(pong, 4) ||
      sys_channel_bind(end, 0, CAP_SLOT_NULL, 0) != SYS_OK ||
      sys_channel_write(peer, NULL, 0, NULL, 0) != SYS_OK ||
      !pending(pong, 0)) {
    return 11;
  }
  // A full channel becomes writable again once a message is read.
  while (sys_channel_write(peer, NULL, 0, NULL, 0) == SYS_OK) {}
  if (sys_channel_bind(peer, SIGNAL_WRITABLE | SIGNAL_PEER_CLOSED, pong, 8) !=
          SYS_OK ||
      !pending(pong, 0) ||
      sys_channel_read(end, NULL, 0, &length, NULL, 0, &count) != SYS_OK ||
      !pending(pong, 8)) {
    return 12;
  }
  // The binding keeps working when the bound capability has been deleted.
  uint32_t copy;
  if (sys_cap_copy(pong, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, &copy) != SYS_OK) {
    return 13;
  }
  sys_cap_delete(pong);
  sys_cap_delete(end);
  if (!pending(copy, 8)) {
    return 13;
  }
  sys_cap_delete(copy);
  sys_cap_delete(peer);
  sys_cap_delete(ping);
  return 0;
}

static void wait_until_moved(uintptr_t arg) {
  (void)arg;
  sys_notification_signal(ping, 1);
  thread_result =
      sys_object_wait_one(end, SIGNAL_READABLE, TIMEOUT_FOREVER, NULL);
  sys_notification_signal(pong, 1);
  sys_exit(0);
}

// Only one capability to an endpoint exists, which keeps it open wherever it is.
static int test_channel_moves(void) {
  uint32_t moved;
  uint32_t observed;
  uint64_t bits;
  if (!create_channel(&end, &peer) || !create_notifications() ||
      sys_cap_copy(end, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, &moved) !=
          SYS_ERR_UNSUPPORTED ||
      sys_cap_move(end, CAP_SLOT_CNODE, peer, NULL) != SYS_ERR_ALREADY_MAPPED ||
      sys_channel_bind(end, SIGNAL_READABLE, pong, 2) != SYS_OK) {
    return 14;
  }
  // Whoever had it before stops waiting, and is not told about it any more.
  uint32_t before = end;
  if (!start_thread(wait_until_moved, 0) ||
      sys_notification_wait(ping, TIMEOUT_FOREVER, &bits) != SYS_OK) {
    return 14;
  }
  sys_notification_wait(ping, MILLISECOND, &bits);
  if (sys_cap_move(end, CAP_SLOT_CNODE, UNUSED_SLOT, &moved) != SYS_OK ||
      sys_notification_wait(pong, TIMEOUT_FOREVER, &bits) != SYS_OK ||
      bits != 1 || thread_result != SYS_ERR_INVALID_CAP ||
      sys_channel_write(before, NULL, 0, NULL, 0) != SYS_ERR_INVALID_CAP ||
      sys_channel_write(peer, NULL, 0, NULL, 0) != SYS_OK ||
      !pending(pong, 0)) {
    return 15;
  }
  if (sys_channel_write(moved, NULL, 0, NULL, 0) != SYS_OK ||
      sys_object_wait_one(peer, SIGNAL_READABLE, 0, &observed) != SYS_OK ||
      (observed & SIGNAL_PEER_CLOSED)) {
    return 15;
  }
  // The same goes for one which is sent.
  uint32_t a;
  uint32_t b;
  size_t size;
  size_t count;
  if (!create_channel(&a, &b) ||
      sys_channel_bind(moved, SIGNAL_READABLE, pong, 2) != SYS_OK ||
      !pending(pong, 2) || sys_channel_write(a, NULL, 0, &moved, 1) != SYS_OK ||
      sys_channel_read(b, NULL, 0, &size, &moved, 1, &count) != SYS_OK ||
      sys_channel_write(peer, NULL, 0, NULL, 0) != SYS_OK ||
      !pending(pong, 0) || sys_cap_delete(a) != SYS_OK ||
      sys_cap_delete(b) != SYS_OK) {
    return 16;
  }
  sys_cap_delete(moved);
  if (sys_object_wait_one(peer, SIGNAL_PEER_CLOSED, 0, &observed) != SYS_OK ||
      !(observed & SIGNAL_PEER_CLOSED)) {
    return 16;
  }
  sys_cap_delete(peer);
  delete_notifications();
  return 0;
}

struct message {
  uint32_t id;
  uint32_t value;
};

// Send a value with up to one capability, and get a value and up to one back.
static int call(uint32_t channel, uint32_t* value, uint32_t* cap,
                size_t cap_count, uint64_t timeout_ns) {
  struct message message = {.value = *value};
  const struct channel_call arguments = {
      .request = &message,
      .request_size = sizeof(message),
      .request_caps = cap,
      .request_cap_count = cap_count,
      .reply = &message,
      .reply_capacity = sizeof(message),
      .reply_caps = cap,
      .reply_cap_capacity = cap != NULL,
  };
  size_t size;
  int err = sys_channel_call(channel, &arguments, timeout_ns, &size, NULL);
  if (err == SYS_OK && size != sizeof(message)) {
    return SYS_ERR_INVALID_ARG;
  }
  *value = message.value;
  return err;
}

static void make_calls(uintptr_t index) {
  for (uint32_t i = 0; i < CALLS; ++i) {
    uint32_t sent = (uint32_t)index << 16 | i;
    uint32_t value = sent;
    int err = call(end, &value, NULL, 0, TIMEOUT_FOREVER);
    if (err != SYS_OK || value != ~sent) {
      __atomic_store_n(&thread_result, 1, __ATOMIC_RELAXED);
      break;
    }
  }
  sys_notification_signal(ping, 1ULL << index);
  sys_exit(0);
}

static bool receive_request(struct message* request) {
  size_t size;
  size_t count;
  return sys_object_wait_one(peer, SIGNAL_READABLE, TIMEOUT_FOREVER, NULL) ==
             SYS_OK &&
         sys_channel_read(peer, request, sizeof(*request), &size, NULL, 0,
                          &count) == SYS_OK &&
         size == sizeof(*request) && (request->id & CHANNEL_CALL_ID);
}

// Threads share a channel, and each gets its own replies in whatever order they come.
static int test_shared_calls(void) {
  thread_result = 0;
  if (!create_channel(&end, &peer) || !create_notifications()) {
    return 21;
  }
  for (uintptr_t i = 0; i < CALLERS; ++i) {
    if (!start_thread(make_calls, i)) {
      return 21;
    }
  }
  // All of them wait before any gets a reply, and the last is answered first.
  for (unsigned i = 0; i < CALLS; ++i) {
    struct message requests[CALLERS];
    for (unsigned j = 0; j < CALLERS; ++j) {
      if (!receive_request(&requests[j])) {
        return 22;
      }
    }
    for (unsigned j = CALLERS; j-- > 0;) {
      requests[j].value = ~requests[j].value;
      if (sys_channel_write(peer, &requests[j], sizeof(requests[j]), NULL, 0) !=
          SYS_OK) {
        return 22;
      }
    }
  }
  uint64_t done = 0;
  while (done != (1ULL << CALLERS) - 1) {
    uint64_t bits;
    if (sys_notification_wait(ping, TIMEOUT_FOREVER, &bits) != SYS_OK) {
      return 23;
    }
    done |= bits;
  }
  sys_cap_delete(end);
  sys_cap_delete(peer);
  delete_notifications();
  return thread_result == 0 ? 0 : 23;
}

static void make_short_calls(uintptr_t index) {
  for (uint32_t i = 0; i < CALLS; ++i) {
    uint32_t sent = (uint32_t)index << 16 | i;
    uint32_t value = sent;
    int err = call(end, &value, NULL, 0, i % 32 * SPURIOUS_TIMEOUT);
    if (err != SYS_ERR_TIMED_OUT && (err != SYS_OK || value != ~sent)) {
      // Requests which nobody waits for any more can fill the channel.
      if (err == SYS_ERR_WOULD_BLOCK) {
        sys_yield();
        continue;
      }
      __atomic_store_n(&thread_result, err == SYS_OK ? 1 : err,
                       __ATOMIC_RELAXED);
    }
  }
  sys_notification_signal(ping, 1ULL << index);
  sys_exit(0);
}

// Replies which race against timeouts reach the right call or none.
static int test_racing_calls(void) {
  thread_result = 0;
  if (!create_channel(&end, &peer) || !create_notifications()) {
    return 31;
  }
  for (uintptr_t i = 0; i < CALLERS; ++i) {
    if (!start_thread(make_short_calls, i)) {
      return 31;
    }
  }
  uint64_t done = 0;
  while (done != (1ULL << CALLERS) - 1) {
    struct message request;
    uint64_t bits;
    if (sys_object_wait_one(peer, SIGNAL_READABLE, MILLISECOND, NULL) ==
        SYS_OK) {
      if (!receive_request(&request)) {
        return 32;
      }
      request.value = ~request.value;
      if (sys_channel_write(peer, &request, sizeof(request), NULL, 0) !=
          SYS_OK) {
        return 32;
      }
    }
    if (sys_notification_wait(ping, 0, &bits) == SYS_OK) {
      done |= bits;
    }
  }
  // No late reply may be left in the channel.
  bool empty =
      sys_object_wait_one(end, SIGNAL_READABLE, 0, NULL) == SYS_ERR_TIMED_OUT;
  sys_cap_delete(end);
  sys_cap_delete(peer);
  delete_notifications();
  if (!empty) {
    return 34;
  }
  return thread_result == 0 ? 0 : 33;
}

enum answer {
  ANSWER_WITH_CAP,
  ANSWER_TOO_LONG,
  ANSWER_EXTRA_CAP,
  ANSWER_CLOSE,
  ANSWER_DELETE_CALLER,
};

static void answer_one(uintptr_t answer) {
  struct {
    struct message message;
    uint32_t extra;
  } reply = {0};

  uint32_t caps[2];
  size_t size;
  size_t count;
  sys_object_wait_one(peer, SIGNAL_READABLE, TIMEOUT_FOREVER, NULL);
  thread_result = sys_channel_read(peer, &reply.message, sizeof(reply.message),
                                   &size, caps, 1, &count);
  if (answer == ANSWER_CLOSE || answer == ANSWER_DELETE_CALLER) {
    sys_cap_delete(caps[0]);
    sys_cap_delete(answer == ANSWER_CLOSE ? peer : end);
  } else {
    if (answer == ANSWER_EXTRA_CAP) {
      sys_notification_create(CAP_SLOT_ANY, &caps[count++]);
    }
    int err = sys_channel_write(
        peer, &reply,
        answer == ANSWER_TOO_LONG ? sizeof(reply) : sizeof(reply.message), caps,
        count);
    thread_result = thread_result == SYS_OK ? err : thread_result;
  }
  sys_notification_signal(ping, 1);
  sys_exit(0);
}

// Make a call with a capability which another thread answers.
static int answered_call(enum answer answer, uint32_t* cap) {
  uint32_t value = 0;
  uint64_t bits;
  if (!start_thread(answer_one, answer)) {
    return 1;
  }
  int err = call(end, &value, cap, 1, TIMEOUT_FOREVER);
  sys_notification_wait(ping, TIMEOUT_FOREVER, &bits);
  return thread_result == SYS_OK ? err : 1;
}

static bool is_free(uint32_t slot) {
  return sys_cap_move(slot, CAP_SLOT_CNODE, slot, NULL) == SYS_ERR_INVALID_CAP;
}

static int test_call_failures(void) {
  uint32_t a;
  uint32_t b;
  uint32_t value = 0;
  struct message message;
  if (!create_channel(&end, &peer) || !create_notifications() ||
      !create_channel(&a, &b)) {
    return 24;
  }
  // A capability goes there and back.
  if (answered_call(ANSWER_WITH_CAP, &b) != SYS_OK ||
      sys_channel_write(b, NULL, 0, NULL, 0) != SYS_OK ||
      sys_object_wait_one(a, SIGNAL_READABLE, 0, NULL) != SYS_OK) {
    return 24;
  }
  // Those in a reply which does not fit are not kept.
  if (answered_call(ANSWER_TOO_LONG, &b) != SYS_ERR_BUFFER_TOO_SMALL ||
      sys_object_wait_one(a, SIGNAL_PEER_CLOSED, 0, NULL) != SYS_OK ||
      sys_cap_delete(a) != SYS_OK || !create_channel(&a, &b) ||
      answered_call(ANSWER_EXTRA_CAP, &b) != SYS_ERR_BUFFER_TOO_SMALL) {
    return 25;
  }
  // The reply to a call which has timed out is dropped, with what it brings.
  struct message late;
  uint32_t cap;
  if (sys_cap_delete(a) != SYS_OK || !create_channel(&a, &b) ||
      call(end, &value, NULL, 0, MILLISECOND) != SYS_ERR_TIMED_OUT ||
      !receive_request(&late) ||
      sys_channel_write(peer, &late, sizeof(late), &b, 1) != SYS_OK ||
      sys_object_wait_one(a, SIGNAL_PEER_CLOSED, 0, NULL) != SYS_OK ||
      sys_object_wait_one(end, SIGNAL_READABLE, 0, NULL) != SYS_ERR_TIMED_OUT) {
    return 26;
  }
  // Other messages, and calls in the other direction, are not mistaken for one.
  message.id = 5;
  if (sys_channel_write(peer, &message, sizeof(message), NULL, 0) != SYS_OK ||
      sys_object_wait_one(end, SIGNAL_READABLE, 0, NULL) != SYS_OK ||
      call(peer, &value, NULL, 0, MILLISECOND) != SYS_ERR_TIMED_OUT ||
      sys_channel_read(end, &message, sizeof(message), NULL, NULL, 0, NULL) !=
          SYS_OK ||
      message.id != 5 ||
      sys_channel_read(end, &message, sizeof(message), NULL, NULL, 0, NULL) !=
          SYS_OK ||
      !(message.id & CHANNEL_CALL_ID)) {
    return 27;
  }
  // Failed calls give up the capabilities too.
  struct channel_call arguments = {
      .request = &message,
      .request_size = sizeof(message.id) - 1,
      .request_caps = &cap,
      .request_cap_count = 1,
      .reply = &message,
      .reply_capacity = sizeof(message),
  };
  if (sys_notification_create(CAP_SLOT_ANY, &cap) != SYS_OK ||
      sys_channel_call(end, &arguments, 0, NULL, NULL) != SYS_ERR_INVALID_ARG ||
      !is_free(cap) || sys_notification_create(CAP_SLOT_ANY, &cap) != SYS_OK) {
    return 28;
  }
  arguments.request_size = sizeof(message);
  arguments.reply = (void*)(uintptr_t)test_call_failures;
  if (sys_channel_call(end, &arguments, 0, NULL, NULL) != SYS_ERR_INVALID_ARG ||
      !is_free(cap) ||
      sys_object_wait_one(peer, SIGNAL_READABLE, 0, NULL) !=
          SYS_ERR_TIMED_OUT ||
      sys_channel_call(end, (const struct channel_call*)16, 0, NULL, NULL) !=
          SYS_ERR_INVALID_ARG) {
    return 28;
  }
  // The call ends if either end closes.
  sys_cap_delete(a);
  if (!create_channel(&a, &b) ||
      answered_call(ANSWER_CLOSE, &b) != SYS_ERR_PEER_CLOSED) {
    return 29;
  }
  sys_cap_delete(a);
  sys_cap_delete(end);
  if (!create_channel(&a, &b) || !create_channel(&end, &peer) ||
      answered_call(ANSWER_DELETE_CALLER, &b) != SYS_ERR_INVALID_CAP) {
    return 30;
  }
  sys_cap_delete(a);
  sys_cap_delete(peer);
  delete_notifications();
  return 0;
}

// Closing a channel closes endpoints in its unread messages, and so on down.
static int test_nested_channels(void) {
  uint32_t first;
  uint32_t inner;
  if (!create_channel(&first, &inner)) {
    return 17;
  }
  for (int i = 0; i < NESTED_CHANNELS; ++i) {
    uint32_t sender;
    uint32_t outer;
    if (!create_channel(&sender, &outer) ||
        sys_channel_write(sender, NULL, 0, &inner, 1) != SYS_OK) {
      return 18;
    }
    sys_cap_delete(sender);
    inner = outer;
  }
  uint32_t observed;
  if (sys_object_wait_one(first, SIGNAL_PEER_CLOSED, 0, &observed) !=
      SYS_ERR_TIMED_OUT) {
    return 19;
  }
  sys_cap_delete(inner);
  if (sys_object_wait_one(first, SIGNAL_PEER_CLOSED, 0, &observed) != SYS_OK) {
    return 20;
  }
  sys_cap_delete(first);
  return 0;
}

static void wait_until_deleted(uintptr_t use_channel) {
  uint64_t bits;
  uint32_t observed;
  thread_result = use_channel
                      ? sys_object_wait_one(end, SIGNAL_READABLE,
                                            TIMEOUT_FOREVER, &observed)
                      : sys_notification_wait(ping, TIMEOUT_FOREVER, &bits);
  sys_notification_signal(pong, BIT_DONE);
  sys_exit(0);
}

// Deleting the last capability ends waits on it.
static int test_delete_while_waiting(void) {
  for (uintptr_t use_channel = 0; use_channel < 2; ++use_channel) {
    uint64_t bits;
    thread_result = SYS_OK;
    if (!create_notifications() || !create_channel(&end, &peer) ||
        !start_thread(wait_until_deleted, use_channel) ||
        // Give the thread time to block.
        sys_notification_wait(pong, 20 * MILLISECOND, &bits) !=
            SYS_ERR_TIMED_OUT) {
      return 21;
    }
    sys_cap_delete(use_channel ? end : ping);
    if (sys_notification_wait(pong, 5000 * MILLISECOND, &bits) != SYS_OK ||
        thread_result != SYS_ERR_INVALID_CAP) {
      return 22;
    }
    sys_cap_delete(use_channel ? ping : end);
    sys_cap_delete(peer);
    sys_cap_delete(pong);
  }
  return 0;
}

// Failing to grow the capability table on read leaves the message and its
// capabilities queued instead of silently dropping them.
static int test_receive_caps_oom(void) {
  uint32_t a;
  uint32_t b;
  uint32_t filler;
  uint32_t holder = CAP_SLOT_NULL;
  uint32_t fillers[64];
  size_t filler_count = 0;
  if (!create_channel(&end, &peer) || !create_channel(&a, &b) ||
      sys_notification_create(CAP_SLOT_ANY, &filler) != SYS_OK ||
      sys_channel_write(peer, NULL, 0, &b, 1) != SYS_OK) {
    return 31;
  }

  // Reserve all remaining memory so allocating a capability block fails.
  size_t avail = 0;
  if (sys_vspace_info(CAP_SLOT_VSPACE, VSPACE_MEMORY_AVAILABLE, &avail) !=
      SYS_OK) {
    return 32;
  }
  size_t reserved = (avail & ~(size_t)(FRAME_SIZE - 1)) + FRAME_SIZE;
  while (reserved >= 16 * FRAME_SIZE) {
    if (sys_vspace_create(reserved, MEMORY_UNLIMITED, CAP_SLOT_ANY, &holder) ==
        SYS_OK) {
      break;
    }
    reserved -= FRAME_SIZE;
  }
  if (holder == CAP_SLOT_NULL) {
    return 32;
  }

  // Fill every inline slot until growing the table fails with SYS_ERR_NO_MEM.
  int err = SYS_OK;
  while (filler_count < 64) {
    uint32_t slot;
    err = sys_cap_copy(filler, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, &slot);
    if (err != SYS_OK) {
      break;
    }
    fillers[filler_count++] = slot;
  }
  int result = 0;
  uint32_t received = CAP_SLOT_NULL;
  uint32_t observed = 0;
  if (err != SYS_ERR_NO_MEM) {
    result = 33;
  } else {
    size_t length = 0;
    size_t count = 0;
    // Reading fails with NO_MEM while leaving the message and capability intact.
    if (sys_channel_read(end, NULL, 0, &length, &received, 1, &count) !=
            SYS_ERR_NO_MEM ||
        received != CAP_SLOT_NULL ||
        sys_object_wait_one(a, SIGNAL_PEER_CLOSED, 0, &observed) !=
            SYS_ERR_TIMED_OUT ||
        sys_object_wait_one(end, SIGNAL_READABLE, 0, &observed) != SYS_OK) {
      result = 34;
    } else if (filler_count == 0 ||
               sys_cap_delete(fillers[--filler_count]) != SYS_OK ||
               sys_channel_read(end, NULL, 0, &length, &received, 1, &count) !=
                   SYS_OK ||
               count != 1 || received == CAP_SLOT_NULL) {
      result = 35;
    }
  }

  for (size_t i = 0; i < filler_count; ++i) {
    sys_cap_delete(fillers[i]);
  }
  sys_vspace_destroy(holder);
  if (result == 0 &&
      (sys_channel_write(received, NULL, 0, NULL, 0) != SYS_OK ||
       sys_object_wait_one(a, SIGNAL_READABLE, 0, &observed) != SYS_OK)) {
    result = 36;
  }
  if (received != CAP_SLOT_NULL) {
    sys_cap_delete(received);
  }
  sys_cap_delete(filler);
  sys_cap_delete(a);
  sys_cap_delete(end);
  sys_cap_delete(peer);
  return result;
}

int ipc_test(void) {
  size_t used_before = memory_used(CAP_SLOT_VSPACE);
  int (*const tests[])(void) = {
      test_bits,
      test_timeouts,
      test_wakeups,
      test_channel_wakeups,
      test_binding,
      test_channel_moves,
      test_shared_calls,
      test_racing_calls,
      test_call_failures,
      test_nested_channels,
      test_delete_while_waiting,
      test_receive_caps_oom,
  };
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    int failed_step = tests[i]();
    if (failed_step != 0) {
      return failed_step;
    }
  }
  // The next test must not find threads which are still exiting.
  if (!wait_memory_used(used_before)) {
    return 99;
  }
  return 0;
}
