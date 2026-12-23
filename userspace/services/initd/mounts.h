#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/cpio.h>
#include <program/console.h>

// Add the root directory of a filesystem, taking over the channel. Closes it if there
// are too many.
void mounts_add(uint32_t channel);

// Decide where programs see the filesystems, once all have been added. The arguments are
// those which the system was started with. If they say what the root is, nothing else is
// used instead. Otherwise the file does. Both may be NULL.
void mounts_arrange(const char* arguments, const struct cpio_file* config);

// Whether the root may not be what somebody wanted, which has been logged.
bool mounts_doubtful(void);

// Open a new connection to each filesystem for a program, as its namespace.
void mounts_open(struct program_startup* startup);
