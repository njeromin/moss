#pragma once

#include <stdint.h>

// Messages between a block device driver and its client. The client first shares
// memory with the driver, and requests then refer to it by number, so that data
// is never copied through the channel. Several requests can be outstanding, and
// replies come in the order in which they finish. Requests which have not been
// answered may be carried out in any order.

// Unit of positions and disk sizes, whatever the disk's own block size is.
#define BLK_SECTOR_SIZE 512

enum blk_operation {
  BLK_OP_INFO = 1,
  // Share the frame sent with the request. The driver needs the right to read it,
  // and the right to write it for BLK_OP_READ.
  BLK_OP_ATTACH,
  // Fails with BLK_ERR_BUSY while requests are using the buffer.
  BLK_OP_DETACH,
  BLK_OP_READ,
  BLK_OP_WRITE,
  // Make every write which has been answered survive a loss of power.
  BLK_OP_FLUSH,
};

enum blk_status {
  BLK_OK = 0,
  BLK_ERR_INVALID = -1,
  BLK_ERR_IO = -2,
  BLK_ERR_READ_ONLY = -3,
  BLK_ERR_BUSY = -4,
  BLK_ERR_NO_RESOURCES = -5,
  // These come from the client library, not from the driver.
  BLK_ERR_DISCONNECTED = -6,
  BLK_ERR_WOULD_BLOCK = -7,
  BLK_ERR_PROTOCOL = -8,
};

struct blk_request {
  uint64_t id;  // Chosen by the client and returned in the reply.
  uint32_t operation;
  uint32_t buffer;
  // Transfers cover whole blocks of the disk, so both the position and the
  // length must be multiples of its block size.
  uint64_t sector;
  uint64_t offset;  // Within the buffer, in bytes.
  uint32_t length;  // In bytes, up to the disk's max_transfer.
  uint32_t reserved;
};

#define BLK_INFO_READ_ONLY (1u << 0)

struct blk_reply {
  uint64_t id;
  int32_t status;
  uint32_t buffer;  // For BLK_OP_ATTACH.
  // The rest is for BLK_OP_INFO.
  uint64_t sectors;
  uint32_t flags;
  uint32_t block_size;    // In bytes, a multiple of the sector size.
  uint32_t max_transfer;  // In bytes, a multiple of the block size.
  uint32_t reserved;
};

_Static_assert(sizeof(struct blk_request) == 40, "no padding");
_Static_assert(sizeof(struct blk_reply) == 40, "no padding");
