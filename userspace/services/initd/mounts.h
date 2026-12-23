#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <common/cpio.h>
#include <program/console.h>

// Add the root directory of a filesystem, taking over the channel. Closes it if there
// are too many.
void mounts_add(uint32_t channel);

// Decide where programs see the filesystems, once all have been added. The file says
// where the root is and may be NULL.
void mounts_arrange(const struct cpio_file* config);

// Open a new connection to each filesystem for a program, as its namespace.
void mounts_open(struct program_startup* startup);
