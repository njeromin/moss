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

// These return a syscall error code.

// Load a static ELF executable into a new process. Segments are filled in at
// scratch, a page-aligned address in the caller which must have enough free
// space after it for the largest one. Nothing stays mapped there.
int program_load(const void* elf, size_t elf_size, uintptr_t scratch,
                 struct program* out);

// Copy a capability into a slot of the program, with the same rights.
int program_grant(const struct program* program, uint32_t slot,
                  uint32_t program_slot);

// Start the program and drop the capabilities used to set it up. If it cannot be
// started, it is destroyed. The program must not be used afterwards.
int program_start(const struct program* program);

// Discard a program which has not been started.
void program_destroy(const struct program* program);
