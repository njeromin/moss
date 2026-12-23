#pragma once

#include <stdint.h>

// Capabilities which partd is started with, for one disk.

// Client end of a channel to the disk, which speaks the protocol in blk/protocol.h.
#define PARTD_SLOT_DISK 10
// Channel on which partd announces partitions to the process which started it. Each
// message is a blk_partition with one capability, the client end of a channel which
// speaks the same protocol as the disk, but only reaches the partition. partd closes the
// channel once it has announced every partition.
#define PARTD_SLOT_PARTITIONS 11

// Number for a disk without a partition table, which is announced as a whole.
#define BLK_WHOLE_DISK 0

struct blk_partition {
  uint32_t number;  // Its place in the partition table, starting at one.
};
