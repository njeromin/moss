#include "testchild.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>

#define FUZZ_CALLS 3000
#define WAITING_THREADS 400
#define MIGRATING_THREADS 6

static uint32_t ping;
static uint32_t pong;
static uint8_t action;
static uint32_t call_end;
static uint32_t answer_end;
static uint32_t migrating[MIGRATING_THREADS];
static uint32_t random_state;
static _Alignas(FRAME_SIZE) uint8_t page[FRAME_SIZE];

static void reply(void) {
  sys_channel_write(TESTCHILD_SLOT_CONTROL, &action, sizeof(action), NULL, 0);
}

static _Noreturn void spin(void) {
  for (volatile unsigned i = 0;; ++i) {}
}

static _Noreturn void crash(void) {
  *(volatile uint32_t*)16 = 0;
  spin();
}

static void spin_thread(uintptr_t arg) {
  (void)arg;
  spin();
}

static void yield_thread(uintptr_t arg) {
  (void)arg;
  for (;;) {
    sys_yield();
  }
}

static void sleep_thread(uintptr_t arg) {
  (void)arg;
  sys_object_wait_one(TESTCHILD_SLOT_CONTROL, SIGNAL_READABLE, TIMEOUT_FOREVER,
                      NULL);
  spin();
}

static void futex_thread(uintptr_t arg) {
  (void)arg;
  static uint32_t never_changed;
  sys_futex_wait(&never_changed, 0, TIMEOUT_FOREVER);
  spin();
}

// Two of these keep waking each other, so that they often change state.
static void ping_thread(uintptr_t first) {
  for (;;) {
    uint64_t bits;
    sys_notification_signal(first ? ping : pong, 1);
    sys_notification_wait(first ? pong : ping, TIMEOUT_FOREVER, &bits);
  }
}

// These two keep calling and answering, with a capability going back and forth.
static void call_thread(uintptr_t arg) {
  (void)arg;
  uint32_t cap = CAP_SLOT_NULL;
  sys_notification_create(CAP_SLOT_ANY, &cap);
  for (;;) {
    uint32_t message = 0;
    const struct channel_call call = {
        .request = &message,
        .request_size = sizeof(message),
        .request_caps = &cap,
        .request_cap_count = 1,
        .reply = &message,
        .reply_capacity = sizeof(message),
        .reply_caps = &cap,
        .reply_cap_capacity = 1,
    };
    sys_channel_call(call_end, &call, TIMEOUT_FOREVER, NULL, NULL);
  }
}

static void answer_thread(uintptr_t arg) {
  (void)arg;
  for (;;) {
    uint32_t message;
    uint32_t cap;
    size_t size;
    size_t count;
    sys_object_wait_one(answer_end, SIGNAL_READABLE, TIMEOUT_FOREVER, NULL);
    if (sys_channel_read(answer_end, &message, sizeof(message), &size, &cap, 1,
                         &count) == SYS_OK) {
      sys_channel_write(answer_end, &message, size, &cap, count);
    }
  }
}

static void late_thread(uintptr_t arg) {
  (void)arg;
  uint64_t bits;
  sys_notification_wait(ping, 1000000, &bits);
  reply();
  sys_exit(TESTCHILD_STATUS);
}

static void exiting_thread(uintptr_t arg) {
  (void)arg;
  sys_process_exit(TESTCHILD_STATUS);
}

// Keep moving itself, and the thread started before it.
static void migrate_thread(uintptr_t index) {
  size_t count = 1;
  sys_cpu_info(CPU_INFO_COUNT, &count);
  for (size_t i = index;; ++i) {
    struct cpu_set set = {0};
    cpu_set_add(&set, i % count);
    uint32_t task = __atomic_load_n(&migrating[index], __ATOMIC_ACQUIRE);
    if (task != 0) {
      sys_task_set_affinity(task, &set);
    }
    task = __atomic_load_n(&migrating[index / 2], __ATOMIC_ACQUIRE);
    if (task != 0) {
      sys_task_set_affinity(task, i % 3 == 0 ? NULL : &set);
    }
    sys_yield();
  }
}

static void start_migrating(void) {
  for (size_t i = 0; i < MIGRATING_THREADS; ++i) {
    uint32_t task;
    if (sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)migrate_thread, i,
                        CAP_SLOT_ANY, &task) == SYS_OK) {
      __atomic_store_n(&migrating[i], task, __ATOMIC_RELEASE);
      sys_task_start(task, 0);
    }
  }
}

static void start(void (*entry)(uintptr_t), uintptr_t arg) {
  uint32_t task;
  if (sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)entry, arg, CAP_SLOT_ANY,
                      &task) == SYS_OK) {
    sys_task_start(task, 0);
    // Keep the capability, which must not keep the process.
  }
}

static void start_threads(void) {
  start(spin_thread, 0);
  start(yield_thread, 0);
  start(sleep_thread, 0);
  start(futex_thread, 0);
  start(ping_thread, 0);
  start(ping_thread, 1);
  if (sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &call_end,
                         &answer_end) == SYS_OK) {
    start(call_thread, 0);
    start(answer_thread, 0);
  }
}

static uint32_t next_random(void) {
  random_state = random_state * 1103515245 + 12345;
  return random_state >> 16;
}

static uintptr_t random_pointer(void) {
  const uintptr_t pointers[] = {
      0,
      16,
      (uintptr_t)page,
      (uintptr_t)page + next_random() % FRAME_SIZE,
      // Code, which cannot be written.
      (uintptr_t)spin_thread,
      0x1000000000,
      0x3fffffffff,
      0x8000000000,
      0xffffffc080200000,
      0xffffffff80200000,
      UINTPTR_MAX - next_random() % 64,
  };
  return pointers[next_random() % (sizeof(pointers) / sizeof(pointers[0]))];
}

static size_t random_size(void) {
  const size_t sizes[] = {0,
                          1,
                          next_random() % 64,
                          next_random() % (2 * FRAME_SIZE),
                          FRAME_SIZE,
                          SIZE_MAX,
                          SIZE_MAX - FRAME_SIZE + 1,
                          (size_t)1 << 40};
  return sizes[next_random() % (sizeof(sizes) / sizeof(sizes[0]))];
}

// Any slot but that of the control channel, whose closing means that the process
// has ended.
static uint32_t random_slot(void) {
  uint32_t slot = next_random() % 24;
  return slot == TESTCHILD_SLOT_CONTROL ? CAP_SLOT_ANY : slot;
}

static void fuzz(void) {
  const long calls[] = {
      SYSCALL_CHANNEL_WRITE,
      SYSCALL_CHANNEL_READ,
      SYSCALL_CHANNEL_WRITE,
      SYSCALL_CHANNEL_READ,
      SYSCALL_CHANNEL_CALL,
      SYSCALL_CHANNEL_CREATE,
      SYSCALL_CHANNEL_BIND,
      SYSCALL_NOTIFICATION_CREATE,
      SYSCALL_NOTIFICATION_SIGNAL,
      SYSCALL_NOTIFICATION_WAIT,
      SYSCALL_OBJECT_WAIT_ONE,
      SYSCALL_FRAME_ALLOC,
      SYSCALL_FRAME_INFO,
      SYSCALL_FRAME_SLICE,
      SYSCALL_VSPACE_CREATE,
      SYSCALL_VSPACE_INFO,
      SYSCALL_VSPACE_DESTROY,
      SYSCALL_VSPACE_MAP,
      SYSCALL_TASK_CREATE,
      SYSCALL_TASK_SET_AFFINITY,
      SYSCALL_CPU_INFO,
      SYSCALL_CLOCK_GET,
      SYSCALL_CLOCK_FREQUENCY,
      SYSCALL_FUTEX_WAIT,
      SYSCALL_FUTEX_WAKE,
      SYSCALL_CNODE_CREATE,
      SYSCALL_CAP_COPY,
      SYSCALL_CAP_MOVE,
      SYSCALL_CAP_DELETE,
      SYSCALL_MEMORY_RANGE_INFO,
      SYSCALL_MEMORY_RANGE_SLICE,
      SYSCALL_DEVICE_RANGE_CREATE,
      SYSCALL_DMA_MAP,
      SYSCALL_DMA_CONTEXT_CREATE,
      SYSCALL_IRQ_CREATE,
      SYSCALL_IRQ_BIND,
      SYSCALL_IRQ_ACK,
  };
  for (unsigned i = 0; i < FUZZ_CALLS; ++i) {
    // Slot numbers for messages to send.
    for (size_t j = 0; j < 8; ++j) {
      ((uint32_t*)page)[j] = random_slot();
    }
    long call = calls[next_random() % (sizeof(calls) / sizeof(calls[0]))];
    long args[6];
    args[0] = (long)random_slot();
    for (size_t j = 1; j < 6; ++j) {
      unsigned kind = next_random() % 3;
      args[j] = kind == 0   ? (long)random_slot()
                : kind == 1 ? (long)random_pointer()
                            : (long)random_size();
    }
    if (call == SYSCALL_CHANNEL_WRITE || call == SYSCALL_CHANNEL_READ) {
      args[1] = (long)random_pointer();
      args[2] = (long)random_size();
      args[3] = (long)random_pointer();
      args[4] = next_random() % 10;
    } else if (call == SYSCALL_CHANNEL_CALL && next_random() % 8 != 0) {
      static struct channel_call channel_call;
      channel_call = (struct channel_call){
          .request = (const void*)random_pointer(),
          .request_size = random_size(),
          .request_caps = (const uint32_t*)random_pointer(),
          .request_cap_count = next_random() % 10,
          .reply = (void*)random_pointer(),
          .reply_capacity = random_size(),
          .reply_caps = (uint32_t*)random_pointer(),
          .reply_cap_capacity = next_random() % 10,
      };
      args[1] = (long)&channel_call;
      args[2] = next_random() % 100;
    } else if (call == SYSCALL_NOTIFICATION_WAIT ||
               call == SYSCALL_OBJECT_WAIT_ONE) {
      // Do not wait for long.
      args[1] = next_random() % 100;
      args[2] = next_random() % 100;
    } else if (call == SYSCALL_FUTEX_WAIT || call == SYSCALL_FUTEX_WAKE) {
      args[0] = (long)random_pointer();
      if (next_random() % 2 == 0) {
        // Often the value which is there, to reach the wait.
        args[0] = (long)page;
        args[1] = *(uint32_t*)page;
      }
      args[2] = next_random() % 100;
    } else if (call == SYSCALL_FRAME_ALLOC) {
      args[0] = next_random() % 16;
    }
    long result;
    _syscall6(call, args[0], args[1], args[2], args[3], args[4], args[5],
              &result);
  }
}

static uint32_t waited;
static uint32_t waited_peer;
static unsigned waiting;

static void wait_thread(uintptr_t arg) {
  (void)arg;
  __atomic_fetch_add(&waiting, 1, __ATOMIC_RELAXED);
  sys_object_wait_one(waited, SIGNAL_PEER_CLOSED, TIMEOUT_FOREVER, NULL);
  sys_exit(0);
}

static bool start_waiting_threads(void) {
  if (sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &waited,
                         &waited_peer) != SYS_OK) {
    return false;
  }
  for (unsigned i = 0; i < WAITING_THREADS; ++i) {
    uint32_t task;
    if (sys_task_create(CAP_SLOT_VSPACE, (uintptr_t)wait_thread, 0,
                        CAP_SLOT_ANY, &task) != SYS_OK ||
        sys_task_start(task, 0) != SYS_OK || sys_cap_delete(task) != SYS_OK) {
      return false;
    }
  }
  while (__atomic_load_n(&waiting, __ATOMIC_RELAXED) != WAITING_THREADS) {
    sys_yield();
  }
  // Let the last ones block.
  uint64_t bits;
  sys_notification_wait(ping, 20000000, &bits);
  return true;
}

// The process only ends, and frees the memory, once every thread has run again.
static void exhaust(void) {
  for (size_t frames = (size_t)1 << 20; frames != 0; frames /= 2) {
    while (sys_frame_alloc(frames, CAP_SLOT_ANY, NULL) == SYS_OK) {}
  }
  sys_cap_delete(waited_peer);
}

static int hoard(void) {
  uint32_t shared;
  if (sys_frame_alloc(((size_t)1 << 20) / FRAME_SIZE, CAP_SLOT_ANY, &shared) !=
      SYS_OK) {
    return 1;
  }
  for (size_t frames = 1024; frames != 0; frames /= 2) {
    while (sys_frame_alloc(frames, CAP_SLOT_ANY, NULL) == SYS_OK) {}
  }
  // Make room for the message.
  return sys_cap_delete(ping) == SYS_OK && sys_cap_delete(pong) == SYS_OK &&
                 sys_channel_write(TESTCHILD_SLOT_CONTROL, &action,
                                   sizeof(action), &shared, 1) == SYS_OK &&
                 // Exit once told to.
                 sys_object_wait_one(TESTCHILD_SLOT_CONTROL, SIGNAL_READABLE,
                                     TIMEOUT_FOREVER, NULL) == SYS_OK
             ? 0
             : 1;
}

int main(void) {
  size_t size;
  size_t caps;
  sys_object_wait_one(TESTCHILD_SLOT_CONTROL, SIGNAL_READABLE, TIMEOUT_FOREVER,
                      NULL);
  uint8_t request[2];
  if (sys_channel_read(TESTCHILD_SLOT_CONTROL, request, sizeof(request), &size,
                       NULL, 0, &caps) != SYS_OK ||
      sys_notification_create(CAP_SLOT_ANY, &ping) != SYS_OK ||
      sys_notification_create(CAP_SLOT_ANY, &pong) != SYS_OK) {
    return 1;
  }
  action = request[0];
  random_state = request[1];
  switch (action) {
    case TESTCHILD_EXIT_THREADS:
      start(late_thread, 0);
      sys_exit(TESTCHILD_STATUS_EARLY);
    case TESTCHILD_EXIT_ALL:
    case TESTCHILD_EXIT_ALL_THREAD:
    case TESTCHILD_CRASH_THREADS:
    case TESTCHILD_THREADS:
      start_threads();
      break;
    case TESTCHILD_MIGRATE:
      start_migrating();
      break;
    case TESTCHILD_EXHAUST:
      if (!start_waiting_threads()) {
        return 1;
      }
      break;
    case TESTCHILD_HOARD:
      return hoard();
    default:
      break;
  }
  reply();
  switch (action) {
    case TESTCHILD_EXIT:
    case TESTCHILD_EXIT_ALL:
      return TESTCHILD_STATUS;
    case TESTCHILD_EXIT_ALL_THREAD:
      start(exiting_thread, 0);
      sleep_thread(0);
      break;
    case TESTCHILD_CRASH:
    case TESTCHILD_CRASH_THREADS:
      crash();
    case TESTCHILD_FUZZ:
      fuzz();
      break;
    case TESTCHILD_EXHAUST:
      exhaust();
      break;
    case TESTCHILD_SPIN:
      spin();
    case TESTCHILD_SLEEP:
    case TESTCHILD_THREADS:
    case TESTCHILD_MIGRATE:
      sleep_thread(0);
      break;
    default:
      break;
  }
  return 0;
}
