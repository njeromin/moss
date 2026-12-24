#include <rng/client.h>

#include <string.h>
#include <syscall.h>
#include <rng/protocol.h>

int rng_read(uint32_t channel, void* data, size_t size) {
  uint8_t* out = data;
  while (size != 0) {
    uint32_t want = size < RNG_MAX_BYTES ? (uint32_t)size : RNG_MAX_BYTES;
    struct rng_request request = {.op = RNG_OP_READ, .length = want};
    struct rng_reply reply;
    struct channel_call call = {
        .request = &request,
        .request_size = sizeof(request),
        .reply = &reply,
        .reply_capacity = sizeof(reply),
    };
    size_t reply_size = 0;
    size_t reply_caps = 0;
    int err = sys_channel_call(channel, &call, TIMEOUT_FOREVER, &reply_size,
                               &reply_caps);
    if (err == SYS_ERR_PEER_CLOSED) {
      return RNG_ERR_DISCONNECTED;
    }
    if (err != SYS_OK) {
      return RNG_ERR_IO;
    }
    if (reply_size != sizeof(reply)) {
      return RNG_ERR_PROTOCOL;
    }
    if (reply.status != RNG_OK) {
      return reply.status;
    }
    if (reply.length == 0 || reply.length > want) {
      return RNG_ERR_PROTOCOL;
    }
    memcpy(out, reply.data, reply.length);
    out += reply.length;
    size -= reply.length;
  }
  return SYS_OK;
}

int rng_clone(uint32_t channel, uint32_t* out_channel) {
  uint32_t client;
  uint32_t server;
  int err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &client, &server);
  if (err != SYS_OK) {
    return RNG_ERR_IO;
  }
  struct rng_request request = {.op = RNG_OP_CLONE};
  struct rng_reply reply;
  struct channel_call call = {
      .request = &request,
      .request_size = sizeof(request),
      .request_caps = &server,
      .request_cap_count = 1,
      .reply = &reply,
      .reply_capacity = sizeof(reply),
  };
  size_t reply_size = 0;
  size_t reply_caps = 0;
  err = sys_channel_call(channel, &call, TIMEOUT_FOREVER, &reply_size,
                         &reply_caps);
  if (err != SYS_OK) {
    sys_cap_delete(client);
    return err == SYS_ERR_PEER_CLOSED ? RNG_ERR_DISCONNECTED : RNG_ERR_IO;
  }
  if (reply_size != sizeof(reply)) {
    sys_cap_delete(client);
    return RNG_ERR_PROTOCOL;
  }
  if (reply.status != RNG_OK) {
    sys_cap_delete(client);
    return reply.status;
  }
  *out_channel = client;
  return RNG_OK;
}
