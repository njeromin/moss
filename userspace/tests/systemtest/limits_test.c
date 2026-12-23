#include "limits_test.h"

#include <syscall.h>
#include <program/program.h>
#include "../testchild/testchild.h"

#define KIB ((size_t)1024)
#define MIB (1024 * KIB)
#define SECOND 1000000000ULL
// Most threads which fit into the limits below.
#define MAX_TASKS 40
// More capabilities than a process can have.
#define MANY_SLOTS 30000
#define PAGES_PER_MIB (MIB / FRAME_SIZE)

static size_t query(uint32_t vspace, uint32_t field) {
  size_t value = 0;
  return sys_vspace_info(vspace, field, &value) == SYS_OK ? value : 0;
}

size_t memory_used(uint32_t vspace) {
  return query(vspace, VSPACE_MEMORY_USED);
}

static size_t own_used(void) {
  return memory_used(CAP_SLOT_VSPACE);
}

static void sleep_briefly(void) {
  uint32_t timer;
  uint64_t bits;
  if (sys_notification_create(CAP_SLOT_ANY, &timer) == SYS_OK) {
    sys_notification_wait(timer, SECOND / 100, &bits);
    sys_cap_delete(timer);
  }
}

bool wait_memory_used(size_t expected) {
  size_t used = own_used();
  for (int i = 0; i < 200 && used != expected; ++i) {
    sleep_briefly();
    used = own_used();
  }
  return used == expected;
}

static int create_task(uint32_t vspace, uint32_t* task) {
  return sys_task_create(vspace, FRAME_SIZE, 0, CAP_SLOT_ANY, task);
}

static bool in_range(size_t value, size_t low, size_t high) {
  return value >= low && value <= high;
}

static int test_info(void) {
  uint32_t vspace;
  size_t before = own_used();
  if (before == 0 || query(CAP_SLOT_VSPACE, VSPACE_MEMORY_LIMIT) <= before ||
      query(CAP_SLOT_VSPACE, VSPACE_MEMORY_AVAILABLE) == 0 ||
      query(CAP_SLOT_VSPACE, VSPACE_MEMORY_AVAILABLE) >
          query(CAP_SLOT_VSPACE, VSPACE_MEMORY_LIMIT) - before ||
      sys_vspace_info(CAP_SLOT_VSPACE, VSPACE_MEMORY_AVAILABLE + 1, NULL) !=
          SYS_ERR_INVALID_ARG ||
      sys_vspace_info(CAP_SLOT_CNODE, 0, NULL) != SYS_ERR_INVALID_CAP) {
    return 1;
  }
  if (sys_vspace_create(2, 1, CAP_SLOT_ANY, &vspace) != SYS_ERR_INVALID_ARG ||
      // Too little for the process itself.
      sys_vspace_create(0, FRAME_SIZE, CAP_SLOT_ANY, &vspace) !=
          SYS_ERR_NO_MEM ||
      sys_vspace_create(SIZE_MAX, SIZE_MAX, CAP_SLOT_ANY, &vspace) !=
          SYS_ERR_NO_MEM ||
      own_used() != before) {
    return 2;
  }
  if (sys_vspace_create(MIB, 2 * MIB, CAP_SLOT_ANY, &vspace) != SYS_OK ||
      query(vspace, VSPACE_MEMORY_RESERVED) != MIB ||
      query(vspace, VSPACE_MEMORY_LIMIT) != 2 * MIB ||
      !in_range(memory_used(vspace), FRAME_SIZE, 64 * KIB) ||
      !in_range(own_used() - before, MIB, MIB + FRAME_SIZE) ||
      sys_vspace_destroy(vspace) != SYS_OK || own_used() != before) {
    return 3;
  }
  return 0;
}

// Threads are charged to their process, up to its limit. Its creator pays too, but
// only for more than what is reserved.
static int test_limit(void) {
  uint32_t vspace;
  uint32_t tasks[MAX_TASKS];
  size_t count = 0;
  size_t before = own_used();
  if (sys_vspace_create(MIB, 2 * MIB, CAP_SLOT_ANY, &vspace) != SYS_OK) {
    return 4;
  }
  size_t reserving = own_used();
  int err = SYS_OK;
  while (count < MAX_TASKS &&
         (err = create_task(vspace, &tasks[count])) == SYS_OK) {
    ++count;
    size_t used = memory_used(vspace);
    if (used > 2 * MIB ||
        own_used() != reserving + (used > MIB ? used - MIB : 0)) {
      return 5;
    }
  }
  // A thread takes less than 100 KiB, so it must have come close.
  if (err != SYS_ERR_NO_MEM || memory_used(vspace) < 2 * MIB - 100 * KIB) {
    return 6;
  }
  // Freeing one makes room for another.
  if (sys_cap_delete(tasks[0]) != SYS_OK ||
      create_task(vspace, &tasks[0]) != SYS_OK) {
    return 7;
  }
  for (size_t i = 0; i < count; ++i) {
    sys_cap_delete(tasks[i]);
  }
  if (own_used() != reserving || sys_vspace_destroy(vspace) != SYS_OK ||
      own_used() != before) {
    return 8;
  }
  return 0;
}

// What is reserved cannot be used by others, but is there when it is needed.
static int test_reserved(void) {
  uint32_t vspace;
  uint32_t other;
  uint32_t task;
  uint32_t frame;
  size_t before = own_used();
  size_t available = query(CAP_SLOT_VSPACE, VSPACE_MEMORY_LIMIT) - before;
  if (sys_vspace_create(available - 64 * KIB, MEMORY_UNLIMITED, CAP_SLOT_ANY,
                        &vspace) != SYS_OK) {
    return 9;
  }
  if (sys_frame_alloc(16, CAP_SLOT_ANY, &frame) != SYS_ERR_NO_MEM ||
      sys_vspace_create(64 * KIB, 64 * KIB, CAP_SLOT_ANY, &other) !=
          SYS_ERR_NO_MEM ||
      create_task(CAP_SLOT_VSPACE, &task) != SYS_ERR_NO_MEM ||
      create_task(vspace, &task) != SYS_OK) {
    return 10;
  }
  if (sys_cap_delete(task) != SYS_OK || sys_vspace_destroy(vspace) != SYS_OK ||
      own_used() != before ||
      sys_frame_alloc(16, CAP_SLOT_ANY, &frame) != SYS_OK ||
      sys_cap_delete(frame) != SYS_OK) {
    return 11;
  }
  return 0;
}

// Whoever creates memory or sends a message pays for it, and not those who get it.
static int test_sharing(void) {
  uint32_t vspace;
  uint32_t frame;
  uint32_t end;
  uint32_t peer;
  size_t before = own_used();
  // This is less than the memory which is shared with it.
  if (sys_vspace_create(0, 256 * KIB, CAP_SLOT_ANY, &vspace) != SYS_OK) {
    return 12;
  }
  size_t created = own_used();
  size_t child = memory_used(vspace);
  if (sys_frame_alloc(PAGES_PER_MIB, CAP_SLOT_ANY, &frame) != SYS_OK ||
      // Besides the memory itself, a page each for two kinds of record.
      !in_range(own_used() - created, MIB, MIB + 2 * FRAME_SIZE) ||
      sys_vspace_map(vspace, frame, VADDR_ANY, 0, MAP_TO_END, PROT_READ,
                     NULL) != SYS_OK ||
      // Only page tables and the record of the mapping.
      !in_range(memory_used(vspace) - child, FRAME_SIZE, 4 * FRAME_SIZE)) {
    return 13;
  }
  // It stays charged while the other process keeps it.
  if (sys_cap_delete(frame) != SYS_OK || own_used() - created < MIB ||
      sys_vspace_destroy(vspace) != SYS_OK || own_used() != before) {
    return 14;
  }

  static const uint8_t data[2048];
  if (sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &peer) !=
      SYS_OK) {
    return 15;
  }
  size_t empty = own_used();
  if (sys_channel_write(end, data, sizeof(data), NULL, 0) != SYS_OK ||
      own_used() - empty < FRAME_SIZE || sys_cap_delete(peer) != SYS_OK ||
      own_used() != empty || sys_cap_delete(end) != SYS_OK ||
      own_used() != before) {
    return 16;
  }
  return 0;
}

// The table of capabilities grows as needed, and shrinks again.
static int test_many_slots(void) {
  static uint32_t slots[MANY_SLOTS];
  uint32_t notification;
  if (sys_notification_create(CAP_SLOT_ANY, &notification) != SYS_OK) {
    return 21;
  }
  size_t before = own_used();
  size_t count = 0;
  int err = SYS_OK;
  while (count < MANY_SLOTS && err == SYS_OK) {
    err = sys_cap_copy(notification, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0,
                       &slots[count]);
    count += err == SYS_OK;
  }
  if (err != SYS_ERR_NO_SLOT || count < 20000 || own_used() <= before ||
      sys_notification_signal(slots[count - 1], 1) != SYS_OK) {
    return 22;
  }
  for (size_t i = 0; i < count; ++i) {
    sys_cap_delete(slots[i]);
  }
  if (own_used() != before || sys_cap_delete(notification) != SYS_OK) {
    return 23;
  }
  return 0;
}

// A program which allocates all it can is stopped by its limit, and leaves enough
// for others.
static int test_greedy(const void* elf, size_t elf_size) {
  struct program program;
  uint32_t control;
  uint32_t end;
  uint32_t vspace;
  size_t before = own_used();
  const uint8_t request[2] = {TESTCHILD_HOARD, 0};
  if (program_load(elf, elf_size, 0, 8 * MIB, &program) != SYS_OK ||
      sys_cap_copy(program.vspace, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, &vspace) !=
          SYS_OK ||
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &control, &end) !=
          SYS_OK ||
      program_give(&program, end, TESTCHILD_SLOT_CONTROL) != SYS_OK ||
      program_start(&program) != SYS_OK ||
      sys_channel_write(control, request, sizeof(request), NULL, 0) != SYS_OK) {
    return 17;
  }
  // It replies once it cannot get any more, and sends some of the memory along.
  uint8_t reply;
  uint32_t frame;
  size_t size;
  size_t caps;
  if (sys_object_wait_one(control, SIGNAL_READABLE, 5 * SECOND, NULL) !=
          SYS_OK ||
      sys_channel_read(control, &reply, sizeof(reply), &size, &frame, 1,
                       &caps) != SYS_OK ||
      reply != TESTCHILD_HOARD || caps != 1 ||
      !in_range(memory_used(vspace), 8 * MIB - 64 * KIB, 8 * MIB)) {
    return 18;
  }
  // What this process still holds of it stays charged to the one which ended.
  if (sys_channel_write(control, NULL, 0, NULL, 0) != SYS_OK ||
      sys_object_wait_one(control, SIGNAL_PEER_CLOSED, 5 * SECOND, NULL) !=
          SYS_OK ||
      sys_frame_info(frame, &size) != SYS_OK || size != MIB) {
    return 19;
  }
  size_t used = memory_used(vspace);
  for (int i = 0; i < 1000 && used > 2 * MIB; ++i) {
    sys_yield();
    used = memory_used(vspace);
  }
  if (!in_range(used, MIB, 2 * MIB) || own_used() - before < MIB) {
    return 20;
  }
  sys_cap_delete(frame);
  sys_cap_delete(vspace);
  sys_cap_delete(control);
  return wait_memory_used(before) ? 0 : 21;
}

int limits_test(const void* elf, size_t elf_size) {
  // Threads of earlier tests may still be exiting.
  size_t used;
  do {
    used = own_used();
    sleep_briefly();
  } while (own_used() != used);
  int failed_step = test_info();
  if (failed_step == 0) {
    failed_step = test_limit();
  }
  if (failed_step == 0) {
    failed_step = test_reserved();
  }
  if (failed_step == 0) {
    failed_step = test_sharing();
  }
  if (failed_step == 0) {
    failed_step = test_many_slots();
  }
  return failed_step == 0 ? test_greedy(elf, elf_size) : failed_step;
}
