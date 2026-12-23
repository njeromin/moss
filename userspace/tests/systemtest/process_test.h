#pragma once

#include <stddef.h>

// Exercise ending processes in different states, using the testchild program.
// Returns zero or the failing step.
int process_test(const void* elf, size_t elf_size);
