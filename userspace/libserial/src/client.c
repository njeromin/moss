#include <serial/client.h>

#include <syscall.h>

int serial_read(uint32_t channel, void* data, uint64_t timeout_ns,
                size_t* size) {
  int err = sys_object_wait_one(channel, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                                timeout_ns, NULL);
  if (err != SYS_OK) {
    return err;
  }
  size_t cap_count;
  return sys_channel_read(channel, data, SERIAL_MAX_INPUT, size, NULL, 0,
                          &cap_count);
}

int serial_write(uint32_t channel, const void* data, size_t size) {
  const uint8_t* bytes = data;
  while (size != 0) {
    size_t length =
        size < CHANNEL_MAX_MESSAGE_BYTES ? size : CHANNEL_MAX_MESSAGE_BYTES;
    int err = sys_channel_write(channel, bytes, length, NULL, 0);
    if (err == SYS_ERR_WOULD_BLOCK) {
      err = sys_object_wait_one(channel, SIGNAL_WRITABLE | SIGNAL_PEER_CLOSED,
                                TIMEOUT_FOREVER, NULL);
      if (err == SYS_OK) {
        continue;
      }
    }
    if (err != SYS_OK) {
      return err;
    }
    bytes += length;
    size -= length;
  }
  return SYS_OK;
}
