#include "program_test.h"

#include <syscall.h>
#include <vm.h>
#include <program/program.h>

// More than the capability slots of a process, to show whether any are leaked.
#define ROUNDS 70

int program_test(const void* elf, size_t elf_size) {
  uint32_t frame;
  void* before;
  if (sys_frame_alloc(1, CAP_SLOT_ANY, &frame) != SYS_OK ||
      vm_map(frame, 0, MAP_TO_END, PROT_READ, &before) != SYS_OK ||
      vm_unmap(before, FRAME_SIZE) != SYS_OK) {
    return 5;
  }
  struct program program;
  for (int i = 0; i < ROUNDS; ++i) {
    if (program_load(elf, elf_size, 0, MEMORY_UNLIMITED, &program) != SYS_OK) {
      return 1;
    }
    program_destroy(&program);

    // Not an ELF file, and one which is cut short inside its first segment. Half
    // the file would not do, as debugging data follows the segments.
    if (program_load((const uint8_t*)elf + 1, elf_size - 1, 0, MEMORY_UNLIMITED,
                     &program) != SYS_ERR_INVALID_ARG ||
        program_load(elf, FRAME_SIZE + 16, 0, MEMORY_UNLIMITED, &program) !=
            SYS_ERR_INVALID_ARG) {
      return 2;
    }

    // A program which cannot be started is destroyed.
    if (program_load(elf, elf_size, 0, MEMORY_UNLIMITED, &program) != SYS_OK) {
      return 3;
    }
    program.entry = 0;
    if (program_start(&program) != SYS_ERR_INVALID_ARG) {
      return 4;
    }
  }

  // Loading left nothing mapped, so the first free address is the same.
  void* after;
  if (vm_map(frame, 0, MAP_TO_END, PROT_READ, &after) != SYS_OK ||
      after != before || vm_unmap(after, FRAME_SIZE) != SYS_OK ||
      sys_cap_delete(frame) != SYS_OK) {
    return 5;
  }
  return 0;
}
