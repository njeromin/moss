#include "ipc_test.h"

#include <log.h>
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
  if (sys_cap_copy(ping, CAP_SLOT_CNODE, CAP_SLOT_ANY, 1, 0, &receive_only) !=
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
  if (sys_cap_copy(pong, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 0, &copy) != SYS_OK) {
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

// An endpoint stays open until every copy has been deleted.
static int test_channel_copies(void) {
  uint32_t copy;
  uint32_t observed;
  if (!create_channel(&end, &peer) ||
      sys_cap_copy(end, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 0, &copy) != SYS_OK) {
    return 14;
  }
  sys_cap_delete(end);
  if (sys_channel_write(copy, NULL, 0, NULL, 0) != SYS_OK ||
      sys_object_wait_one(peer, SIGNAL_READABLE, 0, &observed) != SYS_OK ||
      (observed & SIGNAL_PEER_CLOSED)) {
    return 15;
  }
  sys_cap_delete(copy);
  if (sys_object_wait_one(peer, SIGNAL_PEER_CLOSED, 0, &observed) != SYS_OK ||
      !(observed & SIGNAL_PEER_CLOSED)) {
    return 16;
  }
  sys_cap_delete(peer);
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

int ipc_test(void) {
  size_t used_before = memory_used(CAP_SLOT_VSPACE);
  int (*const tests[])(void) = {
      test_bits,
      test_timeouts,
      test_wakeups,
      test_channel_wakeups,
      test_binding,
      test_channel_copies,
      test_nested_channels,
      test_delete_while_waiting,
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
  log_line("initd: IPC test passed");
  return 0;
}
