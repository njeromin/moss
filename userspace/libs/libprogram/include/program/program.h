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

// Load a static ELF executable into a new process, with these limits in bytes. The
// caller pays for the program itself, and the process for all that it does.
int program_load(const void* elf, size_t elf_size, size_t reserved,
                 size_t limit, struct program* out);

// Copy a capability into a slot of the program, with the same rights. Channels can
// only be given.
int program_grant(const struct program* program, uint32_t slot,
                  uint32_t program_slot);

// Move a capability into a slot of the program. The caller no longer has it, even if
// this fails.
int program_give(const struct program* program, uint32_t slot,
                 uint32_t program_slot);

// Start the program and drop the capabilities used to set it up. If it cannot be
// started, it is destroyed. The program must not be used afterwards.
int program_start(const struct program* program);

// Discard a program which has not been started.
void program_destroy(const struct program* program);
