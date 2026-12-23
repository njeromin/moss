#pragma once

#include <stddef.h>
#include <stdint.h>

// Run a program and connect it to the console until it ends, or until Ctrl-C ends
// it. Closes the file. Returns NULL, or why it could not run.
const char* run(uint32_t file, uint64_t file_size, uint32_t directory,
                const char* const* arguments, size_t count);
