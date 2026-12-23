#pragma once

#include <stdint.h>
#include <common/cpio.h>

// Start ext2d for a disk, giving it the channel, and get a channel for the root
// directory. This closes if ext2d finds no filesystem, which it logs. The clock is
// copied, and may be CAP_SLOT_NULL. Returns a syscall error code.
int filesystem_start(uint32_t disk, uint32_t clock,
                     const struct cpio_file* ext2d, uint32_t* root);
