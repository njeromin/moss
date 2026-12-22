#pragma once

#include <stddef.h>
#include <stdint.h>

// Exercise loading a valid ELF file and discarding it. Returns zero or the
// failing step.
int program_test(const void* elf, size_t elf_size, uintptr_t scratch);
