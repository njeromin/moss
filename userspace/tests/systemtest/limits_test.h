#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Check that memory is charged to whoever should pay for it, and that limits and
// reservations hold. Needs the testchild program. Returns zero, or the failed step.
int limits_test(const void* elf, size_t elf_size);

// Memory charged to a process, or zero on failure.
size_t memory_used(uint32_t vspace);
// Wait until this process is charged exactly this much, since processes which have
// ended may still be freeing theirs.
bool wait_memory_used(size_t expected);
