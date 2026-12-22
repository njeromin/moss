#pragma once

#include <stddef.h>
#include <stdint.h>

// A program which has been loaded but not started. Its own VSPACE and CNODE
// capabilities are in their reserved slots.
struct program {
  uint32_t vspace;
  uint32_t cnode;
  uintptr_t entry;
};

// Load a static ELF executable into a new process. Returns a syscall error code.
int program_load(const void* elf, size_t elf_size, struct program* out);

// Copy a capability into a slot of the program, with the same rights.
int program_grant(const struct program* program, uint32_t slot,
                  uint32_t program_slot);

// Start the program and drop the capabilities used to set it up.
int program_start(const struct program* program);
