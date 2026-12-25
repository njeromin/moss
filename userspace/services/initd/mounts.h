#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <program/console.h>

// Add the root directory of a filesystem, taking over the channel. Closes it if there
// are too many.
void mounts_add(uint32_t channel);

// Decide where programs see the filesystems, once all have been added. The arguments are
// those which the system was started with, or NULL. There is only a root directory if they
// have root= with one of the disks.
void mounts_arrange(const char* arguments);

// Whether the root may not be what somebody wanted, which has been logged.
bool mounts_doubtful(void);

// Whether a root filesystem was mounted at "/".
bool mounts_has_root(void);

// Open a directory on the root filesystem. Returns an FSD status code.
int mounts_open_root_dir(const char* path, uint32_t* out_channel);

// Read a whole file from the root filesystem into a newly allocated buffer with
// a trailing NUL byte (so text files can be used as C strings). Caller frees
// *out_data. Returns an FSD status code.
int mounts_read_file(const char* path, size_t max_size, void** out_data,
                     size_t* out_size);

// Open a new connection to each filesystem for a program, as its namespace.
void mounts_open(struct program_startup* startup);

// Flush every mounted filesystem to disk.
void mounts_sync(void);
