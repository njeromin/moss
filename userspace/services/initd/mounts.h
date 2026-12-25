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

// Open a new connection to each filesystem for a program, as its namespace.
void mounts_open(struct program_startup* startup);

// Flush every mounted filesystem to disk.
void mounts_sync(void);
