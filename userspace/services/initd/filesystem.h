#pragma once

#include <stdint.h>
#include <common/cpio.h>

// Start ext2d for a disk, giving it the channel, and list what is in the root
// directory.
void filesystem_use(uint32_t disk, const struct cpio_file* ext2d);
