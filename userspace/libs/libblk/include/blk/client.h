#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <blk/protocol.h>

// Client side of a block device channel. These return a blk_status.

// Asynchronous interface.

// Send a request without waiting for it. Fails with BLK_ERR_WOULD_BLOCK if too
// many requests are waiting to be read by the driver.
int blk_submit(uint32_t channel, const struct blk_request* request);
// Get the next reply, in any order. Fails with BLK_ERR_WOULD_BLOCK if there is
// none before the timeout. The outcome of the request is in the reply.
int blk_receive(uint32_t channel, uint64_t timeout_ns, struct blk_reply* reply);

// Synchronous interface. Only for use while no other requests are outstanding.

struct blk_info {
  uint64_t sectors;
  bool read_only;
  uint32_t block_size;    // Transfers must be aligned to this many bytes.
  uint32_t max_transfer;  // Largest length of a transfer in bytes.
};

int blk_get_info(uint32_t channel, struct blk_info* info);
// Share a frame with the driver, which can only write to it if writable is set.
// The caller keeps its capability, and must be allowed to grant it.
int blk_attach(uint32_t channel, uint32_t frame_slot, bool writable,
               uint32_t* buffer);
int blk_detach(uint32_t channel, uint32_t buffer);
// Transfer whole blocks, up to max_transfer bytes.
int blk_read(uint32_t channel, uint64_t sector, uint32_t buffer,
             uint64_t offset, uint32_t length);
int blk_write(uint32_t channel, uint64_t sector, uint32_t buffer,
              uint64_t offset, uint32_t length);
int blk_flush(uint32_t channel);
