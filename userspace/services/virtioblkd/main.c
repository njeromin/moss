#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <blk/protocol.h>
#include <pci/driver.h>
#include "disk.h"

#define WAKE_INTERRUPT 0x1
#define WAKE_CLIENT 0x2

#define MAX_BUFFERS 16
// How long to wait before sending a reply again after running out of memory.
#define RETRY_NS 10000000ULL

// Memory shared by the client. This process never maps it.
struct buffer {
  uint32_t mapping;  // CAP_SLOT_NULL if unused.
  uint64_t address;
  size_t size;
  bool writable;
  unsigned in_flight;
};

static struct buffer buffers[MAX_BUFFERS];

// The client request behind each disk request.
static struct {
  uint32_t id;
  struct buffer* buffer;  // NULL for a flush.
} operations[DISK_MAX_REQUESTS];

// Replies which the client has no room for yet. No request is accepted while
// there are any, so there is at most one for each disk request and one more.
static struct blk_reply replies[DISK_MAX_REQUESTS + 1];
static size_t reply_first;
static size_t reply_count;
static bool closed;

// Send as many replies as possible. Returns whether to try again after a delay.
static bool send_replies(void) {
  while (reply_count != 0) {
    int err = closed ? SYS_OK
                     : sys_channel_write(PCI_DRIVER_SLOT_CLIENT,
                                         &replies[reply_first],
                                         sizeof(replies[0]), NULL, 0);
    if (err == SYS_ERR_WOULD_BLOCK) {
      return false;  // The channel says when there is room.
    }
    if (err == SYS_ERR_NO_MEM) {
      return true;
    }
    if (err != SYS_OK) {
      closed = true;
    }
    reply_first = (reply_first + 1) % (DISK_MAX_REQUESTS + 1);
    --reply_count;
  }
  return false;
}

static void add_reply(struct blk_reply reply) {
  replies[(reply_first + reply_count) % (DISK_MAX_REQUESTS + 1)] = reply;
  ++reply_count;
}

static int attach(uint32_t frame, uint32_t* number) {
  uint32_t index = 0;
  while (index < MAX_BUFFERS && buffers[index].mapping != CAP_SLOT_NULL) {
    ++index;
  }
  if (index == MAX_BUFFERS) {
    return BLK_ERR_NO_RESOURCES;
  }
  struct buffer* buffer = &buffers[index];
  // The client's word is not enough for the size, as a transfer beyond it could
  // reach another buffer.
  if (sys_frame_info(frame, &buffer->size) != SYS_OK) {
    return BLK_ERR_INVALID;
  }
  uint32_t mapping;
  buffer->writable = true;
  int err = sys_dma_map(PCI_DRIVER_SLOT_DMA, frame, 0, MAP_TO_END,
                        PROT_READ | PROT_WRITE, CAP_SLOT_ANY, &mapping);
  if (err == SYS_ERR_RIGHTS) {
    buffer->writable = false;
    err = sys_dma_map(PCI_DRIVER_SLOT_DMA, frame, 0, MAP_TO_END, PROT_READ,
                      CAP_SLOT_ANY, &mapping);
  }
  if (err != SYS_OK) {
    return err == SYS_ERR_RIGHTS ? BLK_ERR_INVALID : BLK_ERR_NO_RESOURCES;
  }
  sys_dma_mapping_info(mapping, &buffer->address);
  buffer->mapping = mapping;
  *number = index;
  return BLK_OK;
}

static struct buffer* find_buffer(uint32_t number) {
  return number < MAX_BUFFERS && buffers[number].mapping != CAP_SLOT_NULL
             ? &buffers[number]
             : NULL;
}

static int detach(uint32_t number) {
  struct buffer* buffer = find_buffer(number);
  if (buffer == NULL) {
    return BLK_ERR_INVALID;
  }
  if (buffer->in_flight != 0) {
    return BLK_ERR_BUSY;
  }
  sys_cap_delete(buffer->mapping);
  buffer->mapping = CAP_SLOT_NULL;
  return BLK_OK;
}

static void start(const struct blk_request* request, struct buffer* buffer,
                  enum disk_operation operation) {
  uint64_t address = 0;
  if (buffer != NULL) {
    address = buffer->address + request->offset;
    ++buffer->in_flight;
  }
  unsigned number =
      disk_start(operation, request->sector, address, request->length);
  operations[number].id = request->id;
  operations[number].buffer = buffer;
}

// Start a transfer if it is valid.
static int transfer(const struct blk_request* request, bool write) {
  struct buffer* buffer = find_buffer(request->buffer);
  uint32_t length = request->length;
  uint32_t block_size = disk_block_size();
  if (buffer == NULL || length == 0 || length > disk_max_transfer() ||
      length % block_size != 0 ||
      request->sector % (block_size / BLK_SECTOR_SIZE) != 0 ||
      request->offset > buffer->size ||
      length > buffer->size - request->offset ||
      request->sector > disk_sectors() ||
      length / BLK_SECTOR_SIZE > disk_sectors() - request->sector ||
      (!write && !buffer->writable)) {
    return BLK_ERR_INVALID;
  }
  if (write && disk_read_only()) {
    return BLK_ERR_READ_ONLY;
  }
  if (disk_failed()) {
    return BLK_ERR_IO;
  }
  start(request, buffer, write ? DISK_WRITE : DISK_READ);
  return BLK_OK;
}

// Handle a request, which has one capability if frame is not CAP_SLOT_NULL.
static void handle(const struct blk_request* request, uint32_t frame) {
  struct blk_reply reply = {.id = request->id, .status = BLK_ERR_INVALID};
  bool started = false;
  if ((frame != CAP_SLOT_NULL) != (request->operation == BLK_OP_ATTACH)) {
    add_reply(reply);
    return;
  }
  switch (request->operation) {
    case BLK_OP_INFO:
      reply.status = BLK_OK;
      reply.sectors = disk_sectors();
      reply.flags = disk_read_only() ? BLK_INFO_READ_ONLY : 0;
      reply.block_size = disk_block_size();
      reply.max_transfer = disk_max_transfer();
      break;
    case BLK_OP_ATTACH:
      reply.status = attach(frame, &reply.buffer);
      break;
    case BLK_OP_DETACH:
      reply.status = detach(request->buffer);
      break;
    case BLK_OP_READ:
    case BLK_OP_WRITE:
      reply.status = transfer(request, request->operation == BLK_OP_WRITE);
      started = reply.status == BLK_OK;
      break;
    case BLK_OP_FLUSH:
      reply.status = disk_failed() ? BLK_ERR_IO : BLK_OK;
      if (reply.status == BLK_OK && disk_caches_writes()) {
        // It only covers writes which have finished, so it need not wait.
        const struct blk_request flush = {.id = request->id};
        start(&flush, NULL, DISK_FLUSH);
        started = true;
      }
      break;
    default:
      break;
  }
  if (!started) {
    add_reply(reply);
  }
}

// Read and handle the next message. Returns false if there is none.
static bool accept_request(void) {
  _Alignas(
      struct blk_request) static uint8_t message[CHANNEL_MAX_MESSAGE_BYTES];
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t size = 0;
  size_t cap_count = 0;
  int err = sys_channel_read(PCI_DRIVER_SLOT_CLIENT, message, sizeof(message),
                             &size, caps, CHANNEL_MAX_MESSAGE_CAPS, &cap_count);
  if (err != SYS_OK) {
    closed = err != SYS_ERR_WOULD_BLOCK;
    return false;
  }
  if (size == sizeof(struct blk_request) && cap_count <= 1) {
    handle((const struct blk_request*)message,
           cap_count == 1 ? caps[0] : CAP_SLOT_NULL);
  } else {
    add_reply((struct blk_reply){.status = BLK_ERR_INVALID});
  }
  // An attached frame is kept by its mapping.
  for (size_t i = 0; i < cap_count; ++i) {
    sys_cap_delete(caps[i]);
  }
  return true;
}

// Send replies, and accept requests for as long as they can be started and
// answered. Returns whether to try again after a delay.
static bool serve_client(void) {
  do {
    if (send_replies()) {
      return true;
    }
  } while (!closed && reply_count == 0 && disk_ready() && accept_request());
  return false;
}

static void finish_requests(void) {
  struct disk_completion completion;
  while (disk_finish(&completion)) {
    struct buffer* buffer = operations[completion.request].buffer;
    if (buffer != NULL) {
      --buffer->in_flight;
    }
    add_reply((struct blk_reply){
        .id = operations[completion.request].id,
        .status = completion.ok ? BLK_OK : BLK_ERR_IO,
    });
  }
}

static int serve(uint32_t wake) {
  int err = sys_irq_bind(PCI_DRIVER_SLOT_IRQ, wake, WAKE_INTERRUPT);
  if (err == SYS_OK) {
    err = sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
  }
  if (err == SYS_OK) {
    err =
        sys_channel_bind(PCI_DRIVER_SLOT_CLIENT,
                         SIGNAL_READABLE | SIGNAL_WRITABLE | SIGNAL_PEER_CLOSED,
                         wake, WAKE_CLIENT);
  }
  bool retry = false;
  // Finish what was started even if the client has gone.
  while (err == SYS_OK && !(closed && disk_in_flight() == 0)) {
    uint64_t bits = 0;
    err =
        sys_notification_wait(wake, retry ? RETRY_NS : TIMEOUT_FOREVER, &bits);
    if (err == SYS_ERR_TIMED_OUT) {
      err = SYS_OK;
      bits = 0;
    }
    if (bits & WAKE_INTERRUPT) {
      disk_interrupt();
      finish_requests();
      sys_irq_ack(PCI_DRIVER_SLOT_IRQ);
    }
    retry = serve_client();
  }
  return err;
}

int main(void) {
  uint32_t wake;
  int err = sys_notification_create(CAP_SLOT_ANY, &wake);
  if (err == SYS_OK) {
    err = disk_open();
  }
  if (err == SYS_OK) {
    log_line("virtioblkd: %u MiB%s", (unsigned)(disk_sectors() / 2048),
             disk_read_only() ? ", read-only" : "");
    err = serve(wake);
    disk_close();
  } else if (err == SYS_ERR_UNSUPPORTED) {
    log_line("virtioblkd: disk is not supported, or would bypass the IOMMU");
  }
  if (err != SYS_OK) {
    log_line("virtioblkd: stopped (error -%u)", (unsigned)-err);
  }
  // Exiting does not close it, so tell the client.
  sys_cap_delete(PCI_DRIVER_SLOT_CLIENT);
  return err != SYS_OK;
}
