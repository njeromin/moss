#include "process_test.h"

#include <stdbool.h>
#include <stdint.h>
#include <syscall.h>
#include <program/program.h>
#include "../testchild/testchild.h"
#include "limits_test.h"

#define ROUNDS 10
#define CHAIN_LENGTH 300
#define TASKS 100
#define SECOND 1000000000ULL

static bool wait_closed(uint32_t channel) {
  uint32_t signals = 0;
  return sys_object_wait_one(channel, SIGNAL_PEER_CLOSED, 5 * SECOND,
                             &signals) == SYS_OK &&
         (signals & SIGNAL_PEER_CLOSED);
}

// Start the program, keeping capabilities to it, and wait for its reply.
static bool start_child(const void* elf, size_t elf_size, uint8_t action,
                        struct program* child, uint32_t* control) {
  static uint8_t seed;
  const uint8_t request[2] = {action, seed++};
  struct program loaded;
  uint32_t end;
  if (program_load(elf, elf_size, 0, MEMORY_UNLIMITED, &loaded) != SYS_OK ||
      sys_cap_copy(loaded.vspace, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0,
                   &child->vspace) != SYS_OK ||
      sys_cap_copy(loaded.cnode, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0,
                   &child->cnode) != SYS_OK ||
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, control, &end) !=
          SYS_OK ||
      program_give(&loaded, end, TESTCHILD_SLOT_CONTROL) != SYS_OK ||
      program_start(&loaded) != SYS_OK ||
      sys_channel_write(*control, request, sizeof(request), NULL, 0) !=
          SYS_OK) {
    return false;
  }
  uint8_t reply;
  size_t size;
  size_t caps;
  return sys_object_wait_one(*control, SIGNAL_READABLE, 5 * SECOND, NULL) ==
             SYS_OK &&
         sys_channel_read(*control, &reply, sizeof(reply), &size, NULL, 0,
                          &caps) == SYS_OK &&
         reply == action;
}

// Capabilities to a process which has ended stay valid but have no effect.
static bool is_ended(const struct program* child) {
  uint32_t frame;
  uint32_t task;
  return sys_frame_alloc(1, CAP_SLOT_ANY, &frame) == SYS_OK &&
         sys_vspace_map(child->vspace, frame, VADDR_ANY, 0, MAP_TO_END,
                        PROT_READ, NULL) == SYS_ERR_INVALID_CAP &&
         sys_cap_copy(frame, child->cnode, CAP_SLOT_ANY, 0, NULL) ==
             SYS_ERR_INVALID_CAP &&
         sys_task_create(child->vspace, FRAME_SIZE, 0, CAP_SLOT_ANY, &task) !=
             SYS_OK &&
         sys_cap_delete(frame) == SYS_OK;
}

static bool has_end(uint32_t vspace, size_t state, int status) {
  size_t actual_state;
  size_t actual_status;
  return sys_vspace_info(vspace, VSPACE_STATE, &actual_state) == SYS_OK &&
         sys_vspace_info(vspace, VSPACE_EXIT_STATUS, &actual_status) ==
             SYS_OK &&
         actual_state == state && (int)actual_status == status;
}

// How a child which has ended should have done so.
static bool ended_as_expected(uint32_t vspace, uint8_t action) {
  switch (action) {
    case TESTCHILD_EXIT:
    case TESTCHILD_EXIT_THREADS:
    case TESTCHILD_EXIT_ALL:
    case TESTCHILD_EXIT_ALL_THREAD:
      return has_end(vspace, VSPACE_EXITED, TESTCHILD_STATUS);
    case TESTCHILD_CRASH:
    case TESTCHILD_CRASH_THREADS:
      return has_end(vspace, VSPACE_CRASHED, 0);
    case TESTCHILD_FUZZ:
    case TESTCHILD_EXHAUST:
      return has_end(vspace, VSPACE_EXITED, 0);
    default:
      return has_end(vspace, VSPACE_DESTROYED, 0);
  }
}

static int test_ending(const void* elf, size_t elf_size, uint8_t action,
                       unsigned round) {
  struct program child;
  uint32_t control;
  if (!start_child(elf, elf_size, action, &child, &control)) {
    return 1;
  }
  bool ends_itself = action < TESTCHILD_SPIN;
  uint32_t late_task = 0;
  if (!ends_itself) {
    // Try to catch its threads in different states.
    for (unsigned i = 0; i < round; ++i) {
      sys_yield();
    }
    uint32_t vspace;
    if (!has_end(child.vspace, VSPACE_ALIVE, 0) ||
        sys_task_create(child.vspace, FRAME_SIZE, 0, CAP_SLOT_ANY,
                        &late_task) != SYS_OK ||
        sys_cap_copy(child.vspace, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, &vspace) !=
            SYS_OK ||
        sys_vspace_destroy(vspace) != SYS_OK) {
      return 2;
    }
  }
  if (!wait_closed(control)) {
    return 3;
  }
  // Known by now, and trying to destroy it does not change it.
  uint32_t copy;
  if (!ended_as_expected(child.vspace, action) ||
      sys_cap_copy(child.vspace, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, &copy) !=
          SYS_OK ||
      sys_vspace_destroy(copy) != SYS_OK ||
      !ended_as_expected(child.vspace, action)) {
    return 7;
  }
  if (!is_ended(&child)) {
    return 4;
  }
  if (!ends_itself && (sys_task_start(late_task, 0) != SYS_ERR_INVALID_ARG ||
                       sys_cap_delete(late_task) != SYS_OK)) {
    return 6;
  }
  // Destroying it again does nothing.
  if (sys_vspace_destroy(child.vspace) != SYS_OK ||
      sys_cap_delete(child.cnode) != SYS_OK ||
      sys_cap_delete(control) != SYS_OK) {
    return 5;
  }
  return 0;
}

// Processes which were never started, each holding the only capability to the
// next, are all destroyed with the first.
static bool test_chain(void) {
  uint32_t end;
  uint32_t held;
  if (sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &held) !=
      SYS_OK) {
    return false;
  }
  for (unsigned i = 0; i < CHAIN_LENGTH; ++i) {
    uint32_t vspace;
    uint32_t cnode;
    if (sys_vspace_create(0, MEMORY_UNLIMITED, CAP_SLOT_ANY, &vspace) !=
            SYS_OK ||
        sys_cnode_create(vspace, CAP_SLOT_ANY, &cnode) != SYS_OK ||
        sys_cap_move(held, cnode, CAP_SLOT_ANY, NULL) != SYS_OK ||
        sys_cap_delete(cnode) != SYS_OK) {
      return false;
    }
    held = vspace;
  }
  uint32_t signals = 0;
  if (sys_object_wait_one(end, SIGNAL_PEER_CLOSED, 0, &signals) == SYS_OK) {
    return false;
  }
  return sys_cap_delete(held) == SYS_OK && wait_closed(end) &&
         sys_cap_delete(end) == SYS_OK;
}

// Capabilities to itself, and to its threads, do not keep a process which was never
// started.
static bool test_self_reference(void) {
  uint32_t end;
  uint32_t held;
  uint32_t vspace;
  uint32_t cnode;
  uint32_t task;
  if (sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &held) !=
          SYS_OK ||
      sys_vspace_create(0, MEMORY_UNLIMITED, CAP_SLOT_ANY, &vspace) != SYS_OK ||
      sys_cnode_create(vspace, CAP_SLOT_ANY, &cnode) != SYS_OK ||
      sys_task_create(vspace, FRAME_SIZE, 0, CAP_SLOT_ANY, &task) != SYS_OK) {
    return false;
  }
  // The task is in there twice.
  const uint32_t slots[] = {vspace, cnode, task, task};
  for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); ++i) {
    if (sys_cap_copy(slots[i], cnode, CAP_SLOT_ANY, 0, NULL) != SYS_OK) {
      return false;
    }
  }
  uint32_t signals;
  if (sys_cap_move(held, cnode, CAP_SLOT_ANY, NULL) != SYS_OK ||
      sys_cap_delete(cnode) != SYS_OK || sys_cap_delete(task) != SYS_OK ||
      // One capability outside is enough to keep it.
      sys_object_wait_one(end, SIGNAL_PEER_CLOSED, 0, &signals) !=
          SYS_ERR_TIMED_OUT) {
    return false;
  }
  return sys_cap_delete(vspace) == SYS_OK && wait_closed(end) &&
         sys_cap_delete(end) == SYS_OK;
}

// Threads which are never started are freed with their capability.
static bool test_unstarted(void) {
  for (unsigned i = 0; i < TASKS; ++i) {
    uint32_t task;
    if (sys_task_create(CAP_SLOT_VSPACE, FRAME_SIZE, 0, CAP_SLOT_ANY, &task) !=
            SYS_OK ||
        sys_cap_delete(task) != SYS_OK) {
      return false;
    }
  }
  return true;
}

int process_test(const void* elf, size_t elf_size) {
  size_t used_before = memory_used(CAP_SLOT_VSPACE);
  for (unsigned round = 0; round < ROUNDS; ++round) {
    for (uint8_t action = 0; action < TESTCHILD_ACTION_COUNT; ++action) {
      if (action == TESTCHILD_HOARD) {
        continue;  // This is for the test of memory limits.
      }
      if (action == TESTCHILD_EXHAUST && round != 0) {
        continue;  // Clearing all memory is slow.
      }
      int failed_step = test_ending(elf, elf_size, action, round);
      if (failed_step != 0) {
        return 10 * (action + 1) + failed_step;
      }
    }
  }
  if (!test_chain()) {
    return 1;
  }
  if (!test_unstarted()) {
    return 2;
  }
  for (unsigned i = 0; i < ROUNDS; ++i) {
    if (!test_self_reference()) {
      return 3;
    }
  }
  return wait_memory_used(used_before) ? 0 : 4;
}
