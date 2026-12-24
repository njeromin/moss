#pragma once

#include <stdint.h>
#include <common/syscall.h>

// Messages between a random number generator driver and its client.

#define RNG_MAX_BYTES 256

enum rng_operation {
  RNG_OP_READ = 1,
  // Attach the channel server end sent with the request as a new client.
  RNG_OP_CLONE = 2,
};

enum rng_status {
  RNG_OK = 0,
  RNG_ERR_INVALID = -1,
  RNG_ERR_IO = -2,
  RNG_ERR_BUSY = -3,
  // These come from the client library, not from the driver.
  RNG_ERR_DISCONNECTED = -4,
  RNG_ERR_PROTOCOL = -5,
};

struct rng_request {
  // Chosen by the client (or kernel for SYSCALL_CHANNEL_CALL) and returned in
  // the reply.
  uint32_t id;
  // enum rng_operation.
  uint32_t op;
  // For RNG_OP_READ: number of random bytes requested, from 1 to RNG_MAX_BYTES.
  uint32_t length;
};

struct rng_reply {
  uint32_t id;
  int32_t status;
  // Number of valid bytes in data (may be less than requested).
  uint32_t length;
  uint8_t data[RNG_MAX_BYTES];
};

_Static_assert(sizeof(struct rng_request) == 12, "no padding");
_Static_assert(sizeof(struct rng_reply) <= CHANNEL_MAX_MESSAGE_BYTES,
               "fits in a channel message");
