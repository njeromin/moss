#pragma once

#include <stdint.h>
#include <program/console.h>

// Must be called before anything else creates or receives capabilities.
void run_init(void);

// Run a program and connect it to the console until it ends, or until Ctrl-C ends
// it. Closes the file, and gives the program the channels in its namespace. Returns
// NULL and its exit status, which is zero if it was stopped, or else what went wrong.
const char* run(uint32_t file, uint64_t file_size,
                const struct program_startup* startup, int* status);
