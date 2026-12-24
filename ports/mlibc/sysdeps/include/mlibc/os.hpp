#pragma once

// What the files of this port share.

#include <stddef.h>
#include <stdint.h>
#include <bits/ansi/timespec.h>
#include <syscall.h>

struct program_startup;

namespace os {

// Convert an error of the kernel or of a filesystem to an errno value.
int from_syscall(int error);
int from_fsd(int status);

// The time to wait, for system calls with a timeout. NULL is forever.
uint64_t to_timeout(const struct timespec *time);

// Find the page with the date. This must run before anything else keeps a capability.
void open_clock();

// Find the channel to the RNG driver. This must run before anything else keeps a capability.
void open_rng();

// Take over the namespace and current directory which the program was given.
void open_files(const struct program_startup &startup);

// Allocate zeroed memory at a multiple of the alignment, which is a power of two. Free it
// with AnonFree. Returns an errno value.
int allocate_aligned(size_t size, size_t alignment, void **pointer);

// The console which the program was started from. These return an errno value.

// Get what has been typed once a whole line has been, which is shown meanwhile. A size
// of zero means that the input has ended.
int console_read(void *buffer, size_t size, size_t *actual);
int console_write(const void *data, size_t size);

// Keep some memory, to be able to write to the console without any other.
void open_console();

} // namespace os
