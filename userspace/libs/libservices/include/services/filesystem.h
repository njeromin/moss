#pragma once

#include <stdint.h>
#include <common/cpio.h>

// Find out which program can use what is on a disk or partition, going by what filesystems
// have near their start. The name is NULL if there is none. The channel can still be given
// to the program afterwards. Returns a blk_status.
int filesystem_find(uint32_t disk, const char** driver);

// Start such a program for a disk, giving it the channel, and get a channel for the root
// directory. This closes if the program cannot use the filesystem, which it logs. The clock is
// copied, and may be CAP_SLOT_NULL. Returns a syscall error code.
int filesystem_start(uint32_t disk, uint32_t clock,
                     const struct cpio_file* driver, uint32_t* root);
