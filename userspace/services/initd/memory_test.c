#include "memory_test.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>

// Free addresses in initd.
#define FIRST_VADDR 0x12000000ULL
#define SECOND_VADDR 0x12100000ULL
#define PROBE_VADDR 0x12200000ULL
#define PROBE_FRAMES 16
#define READ_WRITE (PROT_READ | PROT_WRITE)
#define PATTERN 0x5a5a1234u

static volatile uint32_t* word(uintptr_t vaddr) {
  return (volatile uint32_t*)vaddr;
}

static int map(uint32_t frame, uintptr_t vaddr, uint32_t access) {
  return sys_vspace_map(CAP_SLOT_VSPACE, frame, vaddr, 0, MAP_TO_END, access);
}

static int unmap(uintptr_t vaddr, size_t frames) {
  return sys_vspace_unmap(CAP_SLOT_VSPACE, vaddr, frames * FRAME_SIZE);
}

// Overwrite newly allocated memory, to show whether anything still uses it.
static bool scribble(void) {
  bool ok = true;
  for (unsigned i = 0; i < PROBE_FRAMES; ++i) {
    uint32_t frame;
    uintptr_t vaddr = PROBE_VADDR + i * FRAME_SIZE;
    ok = ok && sys_frame_alloc(1, CAP_SLOT_ANY, &frame) == SYS_OK &&
         map(frame, vaddr, READ_WRITE) == SYS_OK && *word(vaddr) == 0 &&
         sys_cap_delete(frame) == SYS_OK;
    if (ok) {
      *word(vaddr) = ~PATTERN;
    }
  }
  return ok && unmap(PROBE_VADDR, PROBE_FRAMES) == SYS_OK;
}

// Memory lasts until its last capability and mapping have gone.
static int test_lifetime(void) {
  uint32_t frame;
  uint32_t copy;
  if (sys_frame_alloc(1, CAP_SLOT_ANY, &frame) != SYS_OK ||
      map(frame, FIRST_VADDR, READ_WRITE) != SYS_OK) {
    return 1;
  }
  *word(FIRST_VADDR) = PATTERN;
  // Held only by a copy, then only by a mapping, then only by a capability.
  if (sys_cap_copy(frame, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 0, &copy) !=
          SYS_OK ||
      unmap(FIRST_VADDR, 1) != SYS_OK || sys_cap_delete(frame) != SYS_OK ||
      !scribble() || map(copy, SECOND_VADDR, READ_WRITE) != SYS_OK ||
      *word(SECOND_VADDR) != PATTERN) {
    return 2;
  }
  if (sys_cap_delete(copy) != SYS_OK || !scribble() ||
      *word(SECOND_VADDR) != PATTERN || unmap(SECOND_VADDR, 1) != SYS_OK) {
    return 3;
  }
  return 0;
}

static int test_sharing(void) {
  uint32_t frame;
  uint32_t read_only;
  if (sys_frame_alloc(2, CAP_SLOT_ANY, &frame) != SYS_OK ||
      sys_cap_copy(frame, CAP_SLOT_CNODE, CAP_SLOT_ANY, 1, 0, &read_only) !=
          SYS_OK ||
      map(frame, FIRST_VADDR, READ_WRITE) != SYS_OK ||
      map(read_only, SECOND_VADDR, READ_WRITE) != SYS_ERR_RIGHTS ||
      map(read_only, SECOND_VADDR, PROT_READ) != SYS_OK) {
    return 4;
  }
  *word(FIRST_VADDR + FRAME_SIZE) = PATTERN;
  if (*word(SECOND_VADDR + FRAME_SIZE) != PATTERN) {
    return 5;
  }
  sys_cap_delete(read_only);

  // Mappings cannot overlap, and are only removed whole.
  if (map(frame, FIRST_VADDR + FRAME_SIZE, PROT_READ) !=
          SYS_ERR_ALREADY_MAPPED ||
      map(frame, FIRST_VADDR - FRAME_SIZE, PROT_READ) !=
          SYS_ERR_ALREADY_MAPPED ||
      unmap(FIRST_VADDR, 1) != SYS_ERR_INVALID_ARG ||
      unmap(FIRST_VADDR + FRAME_SIZE, 1) != SYS_ERR_INVALID_ARG ||
      unmap(FIRST_VADDR, 3) != SYS_ERR_INVALID_ARG ||
      *word(FIRST_VADDR + FRAME_SIZE) != PATTERN) {
    return 6;
  }
  // Adjacent ones can be removed together.
  if (map(frame, FIRST_VADDR + 2 * FRAME_SIZE, PROT_READ) != SYS_OK ||
      unmap(FIRST_VADDR, 3) != SYS_ERR_INVALID_ARG ||
      unmap(FIRST_VADDR, 4) != SYS_OK || unmap(SECOND_VADDR, 2) != SYS_OK ||
      unmap(SECOND_VADDR, 2) != SYS_ERR_INVALID_ARG) {
    return 7;
  }
  sys_cap_delete(frame);
  return 0;
}

// Memory shared with a process outlives it, and is not lost with a channel.
static int test_transfer(void) {
  uint32_t frame;
  uint32_t copy;
  uint32_t vspace;
  uint32_t cnode;
  uint32_t end;
  uint32_t peer;
  if (sys_frame_alloc(1, CAP_SLOT_ANY, &frame) != SYS_OK ||
      map(frame, FIRST_VADDR, READ_WRITE) != SYS_OK ||
      sys_vspace_create(CAP_SLOT_ANY, &vspace) != SYS_OK ||
      sys_cnode_create(vspace, CAP_SLOT_ANY, &cnode) != SYS_OK ||
      sys_cap_copy(frame, cnode, CAP_SLOT_ANY, 0, 0, NULL) != SYS_OK ||
      sys_vspace_map(vspace, frame, FIRST_VADDR, 0, MAP_TO_END, PROT_READ) !=
          SYS_OK) {
    return 8;
  }
  *word(FIRST_VADDR) = PATTERN;
  sys_cap_delete(cnode);
  if (sys_vspace_destroy(vspace) != SYS_OK || !scribble() ||
      *word(FIRST_VADDR) != PATTERN) {
    return 9;
  }
  if (sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &end, &peer) !=
          SYS_OK ||
      sys_cap_copy(frame, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 0, &copy) !=
          SYS_OK ||
      sys_channel_write(end, NULL, 0, &copy, 1) != SYS_OK) {
    return 10;
  }
  // The unread message is dropped, but not the memory which is still mapped.
  sys_cap_delete(end);
  sys_cap_delete(peer);
  sys_cap_delete(frame);
  if (!scribble() || *word(FIRST_VADDR) != PATTERN ||
      unmap(FIRST_VADDR, 1) != SYS_OK) {
    return 11;
  }
  return 0;
}

static int map_part(uint32_t frame, uintptr_t vaddr, size_t offset,
                    size_t size) {
  return sys_vspace_map(CAP_SLOT_VSPACE, frame, vaddr, offset, size, PROT_READ);
}

// Part of a frame can be mapped, or shared without giving access to the rest.
static int test_parts(void) {
  uint32_t frame;
  uint32_t slice;
  uint32_t inner;
  uint32_t read_only;
  size_t size = 0;
  if (sys_frame_alloc(4, CAP_SLOT_ANY, &frame) != SYS_OK ||
      sys_frame_info(frame, &size) != SYS_OK || size != 4 * FRAME_SIZE ||
      sys_frame_info(CAP_SLOT_VSPACE, &size) != SYS_ERR_INVALID_CAP ||
      map(frame, FIRST_VADDR, READ_WRITE) != SYS_OK) {
    return 12;
  }
  for (uint32_t i = 0; i < 4; ++i) {
    *word(FIRST_VADDR + i * FRAME_SIZE) = PATTERN + i;
  }
  if (map_part(frame, SECOND_VADDR, 2 * FRAME_SIZE, FRAME_SIZE) != SYS_OK ||
      *word(SECOND_VADDR) != PATTERN + 2 || unmap(SECOND_VADDR, 1) != SYS_OK ||
      map_part(frame, SECOND_VADDR, 3 * FRAME_SIZE, 2 * FRAME_SIZE) !=
          SYS_ERR_INVALID_ARG ||
      map_part(frame, SECOND_VADDR, 4 * FRAME_SIZE, MAP_TO_END) !=
          SYS_ERR_INVALID_ARG ||
      map_part(frame, SECOND_VADDR, 1, FRAME_SIZE) != SYS_ERR_INVALID_ARG ||
      map_part(frame, SECOND_VADDR, 0, 0) != SYS_ERR_INVALID_ARG) {
    return 13;
  }

  // Slices of a slice are relative to it and cannot reach outside.
  if (sys_frame_slice(frame, FRAME_SIZE, 2 * FRAME_SIZE, CAP_SLOT_ANY,
                      &slice) != SYS_OK ||
      sys_frame_info(slice, &size) != SYS_OK || size != 2 * FRAME_SIZE ||
      sys_frame_slice(slice, FRAME_SIZE, MAP_TO_END, CAP_SLOT_ANY, &inner) !=
          SYS_OK ||
      sys_frame_info(inner, &size) != SYS_OK || size != FRAME_SIZE ||
      sys_frame_slice(inner, 0, 2 * FRAME_SIZE, CAP_SLOT_ANY, NULL) !=
          SYS_ERR_INVALID_ARG ||
      sys_frame_slice(inner, FRAME_SIZE, MAP_TO_END, CAP_SLOT_ANY, NULL) !=
          SYS_ERR_INVALID_ARG ||
      sys_frame_slice(slice, 0, FRAME_SIZE, CAP_SLOT_CNODE, NULL) !=
          SYS_ERR_ALREADY_MAPPED ||
      map_part(slice, SECOND_VADDR, 0, 3 * FRAME_SIZE) != SYS_ERR_INVALID_ARG) {
    return 14;
  }

  // A slice has the rights of its frame, and keeps the memory allocated.
  if (sys_cap_copy(slice, CAP_SLOT_CNODE, CAP_SLOT_ANY, 1, 0, &read_only) !=
          SYS_OK ||
      sys_cap_delete(slice) != SYS_OK ||
      sys_frame_slice(read_only, 0, FRAME_SIZE, CAP_SLOT_ANY, &slice) !=
          SYS_OK ||
      map(slice, SECOND_VADDR, READ_WRITE) != SYS_ERR_RIGHTS) {
    return 15;
  }
  sys_cap_delete(slice);
  sys_cap_delete(read_only);
  sys_cap_delete(frame);
  if (unmap(FIRST_VADDR, 4) != SYS_OK || !scribble() ||
      map(inner, SECOND_VADDR, PROT_READ) != SYS_OK ||
      *word(SECOND_VADDR) != PATTERN + 2 || sys_cap_delete(inner) != SYS_OK ||
      !scribble() || *word(SECOND_VADDR) != PATTERN + 2 ||
      unmap(SECOND_VADDR, 1) != SYS_OK) {
    return 16;
  }
  // More than there is fails, without disturbing anything.
  return sys_frame_alloc(SIZE_MAX, CAP_SLOT_ANY, NULL) == SYS_ERR_NO_MEM ? 0
                                                                         : 17;
}

int memory_test(void) {
  int (*const tests[])(void) = {test_lifetime, test_sharing, test_transfer,
                                test_parts};
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    int failed_step = tests[i]();
    if (failed_step != 0) {
      return failed_step;
    }
  }
  return 0;
}
