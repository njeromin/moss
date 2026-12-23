#pragma once

#include <stddef.h>
#include <stdint.h>

// Run a program and connect it to the console until it ends, or until Ctrl-C ends
// it. Closes the file, and gives the program the directory. Returns
// NULL and its exit status, which is zero if it was stopped, or else what went wrong.
// Must be called before anything else creates capabilities.
void run_init(void);

const char* run(uint32_t file, uint64_t file_size, uint32_t directory,
                const char* const* arguments, size_t count, int* status);
