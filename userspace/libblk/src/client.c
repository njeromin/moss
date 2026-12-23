#include <blk/client.h>

#include <syscall.h>

static int from_syscall(int err) {
  switch (err) {
    case SYS_OK:
      return BLK_OK;
    case SYS_ERR_WOULD_BLOCK:
    case SYS_ERR_TIMED_OUT:
      return BLK_ERR_WOULD_BLOCK;
    case SYS_ERR_PEER_CLOSED:
      return BLK_ERR_DISCONNECTED;
    case SYS_ERR_NO_MEM:
    case SYS_ERR_NO_SLOT:
      return BLK_ERR_NO_RESOURCES;
    default:
      return BLK_ERR_INVALID;
  }
}

int blk_submit(uint32_t channel, const struct blk_request* request) {
  return from_syscall(
      sys_channel_write(channel, request, sizeof(*request), NULL, 0));
}

int blk_receive(uint32_t channel, uint64_t timeout_ns,
                struct blk_reply* reply) {
  int err = sys_object_wait_one(channel, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                                timeout_ns, NULL);
  if (err != SYS_OK) {
    return from_syscall(err);
  }
  size_t size;
  size_t caps;
  err = sys_channel_read(channel, reply, sizeof(*reply), &size, NULL, 0, &caps);
  if (err == SYS_ERR_BUFFER_TOO_SMALL ||
      (err == SYS_OK && size != sizeof(*reply))) {
    return BLK_ERR_PROTOCOL;
  }
  return from_syscall(err);
}

// Send a request, giving away a capability unless it is CAP_SLOT_NULL, and wait
// for the reply.
static int transact(uint32_t channel, struct blk_request request, uint32_t cap,
                    struct blk_reply* reply) {
  const struct channel_call call = {
      .request = &request,
      .request_size = sizeof(request),
      .request_caps = &cap,
      .request_cap_count = cap != CAP_SLOT_NULL,
      .reply = reply,
      .reply_capacity = sizeof(*reply),
  };
  size_t size;
  int err = sys_channel_call(channel, &call, TIMEOUT_FOREVER, &size, NULL);
  if (err == SYS_ERR_BUFFER_TOO_SMALL ||
      (err == SYS_OK && size != sizeof(*reply))) {
    return BLK_ERR_PROTOCOL;
  }
  return err == SYS_OK ? reply->status : from_syscall(err);
}

int blk_get_info(uint32_t channel, struct blk_info* info) {
  struct blk_reply reply;
  int status = transact(channel, (struct blk_request){.operation = BLK_OP_INFO},
                        CAP_SLOT_NULL, &reply);
  if (status == BLK_OK) {
    info->sectors = reply.sectors;
    info->read_only = (reply.flags & BLK_INFO_READ_ONLY) != 0;
    info->block_size = reply.block_size;
    info->max_transfer = reply.max_transfer;
  }
  return status;
}

int blk_attach(uint32_t channel, uint32_t frame_slot, bool writable,
               uint32_t* buffer) {
  uint32_t copy;
  uint8_t rights =
      CAP_RIGHT_READ | CAP_RIGHT_GRANT | (writable ? CAP_RIGHT_WRITE : 0);
  int err =
      sys_cap_copy(frame_slot, CAP_SLOT_CNODE, CAP_SLOT_ANY, rights, &copy);
  if (err != SYS_OK) {
    return from_syscall(err);
  }
  struct blk_reply reply;
  struct blk_request request = {.operation = BLK_OP_ATTACH};
  int status = transact(channel, request, copy, &reply);
  if (status == BLK_OK) {
    *buffer = reply.buffer;
  }
  return status;
}

int blk_detach(uint32_t channel, uint32_t buffer) {
  struct blk_reply reply;
  struct blk_request request = {.operation = BLK_OP_DETACH, .buffer = buffer};
  return transact(channel, request, CAP_SLOT_NULL, &reply);
}

static int transfer(uint32_t channel, enum blk_operation operation,
                    uint64_t sector, uint32_t buffer, uint64_t offset,
                    uint32_t length) {
  struct blk_reply reply;
  struct blk_request request = {
      .operation = operation,
      .buffer = buffer,
      .sector = sector,
      .offset = offset,
      .length = length,
  };
  return transact(channel, request, CAP_SLOT_NULL, &reply);
}

int blk_read(uint32_t channel, uint64_t sector, uint32_t buffer,
             uint64_t offset, uint32_t length) {
  return transfer(channel, BLK_OP_READ, sector, buffer, offset, length);
}

int blk_write(uint32_t channel, uint64_t sector, uint32_t buffer,
              uint64_t offset, uint32_t length) {
  return transfer(channel, BLK_OP_WRITE, sector, buffer, offset, length);
}

int blk_flush(uint32_t channel) {
  return transfer(channel, BLK_OP_FLUSH, 0, 0, 0, 0);
}
