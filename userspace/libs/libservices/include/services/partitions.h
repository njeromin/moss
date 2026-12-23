#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <common/cpio.h>
#include <blk/partitions.h>

// Start partd for a disk, giving it the channel, and get a channel for
// partitions_next. Returns a syscall error code.
int partitions_start(uint32_t disk, const struct cpio_file* partd,
                     uint32_t* partitions);

// Wait for the next partition and get a channel to it, which is used like one to a
// disk. Returns false once there are no more, after closing the channel for them.
bool partitions_next(uint32_t partitions, struct blk_partition* partition,
                     uint32_t* channel);
