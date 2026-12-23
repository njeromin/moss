#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <vm.h>
#include <blk/client.h>
#include <blk/partitions.h>
#include "table.h"

// All of these can be announced before anybody reads the messages, as the reader may
// wait for a user of the first partition, who needs answers.
#define MAX_PARTITIONS 32
// The driver has few, so nobody may use up all of them.
#define MAX_BUFFERS 4
#define READ_BUFFER_SIZE (32 * 1024)
// How long to wait before trying again after running out of memory.
#define RETRY_NS 10000000ULL

struct partition {
  struct table_entry entry;
  uint32_t channel;  // CAP_SLOT_NULL once the client has gone.
  // The disk's numbers for the buffers of this client, which has its own.
  uint32_t buffers[MAX_BUFFERS];
  bool attached[MAX_BUFFERS];
  // No request is accepted while the last reply has not been sent.
  struct blk_reply reply;
  bool has_reply;
};

static struct blk_info disk;
static bool disk_lost;
static struct partition partitions[MAX_PARTITIONS];
static size_t partition_count;
static size_t open_count;

// For reading the table.
static uint32_t read_buffer;
static const uint8_t* read_contents;

bool table_read_disk(uint64_t block, void* out, size_t length) {
  uint64_t sector = block * (disk.block_size / BLK_SECTOR_SIZE);
  uint32_t largest = disk.max_transfer < READ_BUFFER_SIZE ? disk.max_transfer
                                                          : READ_BUFFER_SIZE;
  for (size_t done = 0; done < length;) {
    uint32_t count =
        length - done < largest ? (uint32_t)(length - done) : largest;
    if (blk_read(PARTD_SLOT_DISK, sector + done / BLK_SECTOR_SIZE, read_buffer,
                 0, count) != BLK_OK) {
      return false;
    }
    memcpy((uint8_t*)out + done, read_contents, count);
    done += count;
  }
  return true;
}

static enum table_result read_table(struct table_entry* entries, size_t* count,
                                    size_t* skipped) {
  uint32_t frame;
  if (sys_frame_alloc(READ_BUFFER_SIZE / FRAME_SIZE, CAP_SLOT_ANY, &frame) !=
      SYS_OK) {
    return TABLE_UNREADABLE;
  }
  void* address;
  int err = vm_map(frame, 0, MAP_TO_END, PROT_READ, &address);
  enum table_result result = TABLE_UNREADABLE;
  if (err == SYS_OK) {
    read_contents = address;
    if (blk_attach(PARTD_SLOT_DISK, frame, true, &read_buffer) == BLK_OK) {
      result =
          table_read(disk.sectors / (disk.block_size / BLK_SECTOR_SIZE),
                     disk.block_size, entries, MAX_PARTITIONS, count, skipped);
      blk_detach(PARTD_SLOT_DISK, read_buffer);
    }
    vm_unmap(address, READ_BUFFER_SIZE);
  }
  sys_cap_delete(frame);
  return result;
}

// Pass on what the disk said, unless it is about the channel to it.
static int from_disk(int status) {
  if (status == BLK_ERR_DISCONNECTED) {
    disk_lost = true;
  }
  return status < BLK_ERR_NO_RESOURCES ? BLK_ERR_IO : status;
}

static int attach(struct partition* partition, uint32_t frame,
                  uint32_t* number) {
  uint32_t index = 0;
  while (index < MAX_BUFFERS && partition->attached[index]) {
    ++index;
  }
  if (index == MAX_BUFFERS) {
    return BLK_ERR_NO_RESOURCES;
  }
  // The client may only allow reading from it, which is enough for writing to the disk.
  int status =
      blk_attach(PARTD_SLOT_DISK, frame, true, &partition->buffers[index]);
  if (status == BLK_ERR_INVALID) {
    status =
        blk_attach(PARTD_SLOT_DISK, frame, false, &partition->buffers[index]);
  }
  if (status == BLK_OK) {
    partition->attached[index] = true;
    *number = index;
  }
  return from_disk(status);
}

static bool has_buffer(const struct partition* partition, uint32_t number) {
  return number < MAX_BUFFERS && partition->attached[number];
}

static int detach(struct partition* partition, uint32_t number) {
  if (!has_buffer(partition, number)) {
    return BLK_ERR_INVALID;
  }
  int status = blk_detach(PARTD_SLOT_DISK, partition->buffers[number]);
  if (status == BLK_OK) {
    partition->attached[number] = false;
  }
  return from_disk(status);
}

// The disk checks everything else about a transfer.
static int transfer(const struct partition* partition,
                    const struct blk_request* request) {
  uint64_t count = partition->entry.count;
  uint64_t length =
      ((uint64_t)request->length + BLK_SECTOR_SIZE - 1) / BLK_SECTOR_SIZE;
  if (!has_buffer(partition, request->buffer) || request->sector > count ||
      length > count - request->sector) {
    return BLK_ERR_INVALID;
  }
  uint64_t sector = partition->entry.first + request->sector;
  uint32_t buffer = partition->buffers[request->buffer];
  return from_disk(request->operation == BLK_OP_READ
                       ? blk_read(PARTD_SLOT_DISK, sector, buffer,
                                  request->offset, request->length)
                       : blk_write(PARTD_SLOT_DISK, sector, buffer,
                                   request->offset, request->length));
}

// Handle a request, which has one capability if frame is not CAP_SLOT_NULL.
static struct blk_reply handle(struct partition* partition,
                               const struct blk_request* request,
                               uint32_t frame) {
  struct blk_reply reply = {.id = request->id, .status = BLK_ERR_INVALID};
  if ((frame != CAP_SLOT_NULL) != (request->operation == BLK_OP_ATTACH)) {
    return reply;
  }
  switch (request->operation) {
    case BLK_OP_INFO:
      reply.status = BLK_OK;
      reply.flags = disk.read_only ? BLK_INFO_READ_ONLY : 0;
      reply.sectors = partition->entry.count;
      reply.block_size = disk.block_size;
      reply.max_transfer = disk.max_transfer;
      break;
    case BLK_OP_ATTACH:
      reply.status = attach(partition, frame, &reply.buffer);
      break;
    case BLK_OP_DETACH:
      reply.status = detach(partition, request->buffer);
      break;
    case BLK_OP_READ:
    case BLK_OP_WRITE:
      reply.status = transfer(partition, request);
      break;
    case BLK_OP_FLUSH:
      reply.status = from_disk(blk_flush(PARTD_SLOT_DISK));
      break;
    default:
      break;
  }
  return reply;
}

static void close_partition(struct partition* partition) {
  sys_cap_delete(partition->channel);
  partition->channel = CAP_SLOT_NULL;
  --open_count;
  for (uint32_t i = 0; i < MAX_BUFFERS; ++i) {
    if (partition->attached[i]) {
      detach(partition, i);
    }
  }
}

enum progress {
  PROGRESS_MORE,
  PROGRESS_IDLE,   // Until its channel says otherwise.
  PROGRESS_RETRY,  // After a delay.
};

// Send the last reply, and handle one request.
static enum progress serve(struct partition* partition) {
  if (partition->channel == CAP_SLOT_NULL) {
    return PROGRESS_IDLE;
  }
  if (partition->has_reply) {
    int err = sys_channel_write(partition->channel, &partition->reply,
                                sizeof(partition->reply), NULL, 0);
    if (err == SYS_ERR_WOULD_BLOCK) {
      return PROGRESS_IDLE;
    }
    if (err == SYS_ERR_NO_MEM) {
      return PROGRESS_RETRY;
    }
    if (err != SYS_OK) {
      close_partition(partition);
      return PROGRESS_IDLE;
    }
    partition->has_reply = false;
  }
  _Alignas(
      struct blk_request) static uint8_t message[CHANNEL_MAX_MESSAGE_BYTES];
  uint32_t caps[CHANNEL_MAX_MESSAGE_CAPS];
  size_t size = 0;
  size_t cap_count = 0;
  int err = sys_channel_read(partition->channel, message, sizeof(message),
                             &size, caps, CHANNEL_MAX_MESSAGE_CAPS, &cap_count);
  if (err != SYS_OK) {
    if (err != SYS_ERR_WOULD_BLOCK) {
      close_partition(partition);
    }
    return PROGRESS_IDLE;
  }
  if (size == sizeof(struct blk_request) && cap_count <= 1) {
    partition->reply = handle(partition, (const struct blk_request*)message,
                              cap_count == 1 ? caps[0] : CAP_SLOT_NULL);
  } else {
    partition->reply = (struct blk_reply){.status = BLK_ERR_INVALID};
  }
  partition->has_reply = true;
  // The driver keeps what it needs of a frame.
  for (size_t i = 0; i < cap_count; ++i) {
    sys_cap_delete(caps[i]);
  }
  return PROGRESS_MORE;
}

// Answer the clients, taking turns, until all have gone. Each has one bit.
static int run(uint32_t wake) {
  uint64_t active = 0;
  uint64_t timeout = TIMEOUT_FOREVER;
  while (open_count != 0 && !disk_lost) {
    uint64_t bits = 0;
    int err = sys_notification_wait(wake, timeout, &bits);
    if (err == SYS_OK) {
      active |= bits;
    } else if (err != SYS_ERR_TIMED_OUT) {
      return err;
    }
    timeout = TIMEOUT_FOREVER;
    for (size_t i = 0; i < partition_count && !disk_lost; ++i) {
      if ((active & (1ULL << i)) == 0) {
        continue;
      }
      switch (serve(&partitions[i])) {
        case PROGRESS_MORE:
          // Only look whether others have become active.
          timeout = 0;
          break;
        case PROGRESS_IDLE:
          active &= ~(1ULL << i);
          break;
        case PROGRESS_RETRY:
          timeout = timeout < RETRY_NS ? timeout : RETRY_NS;
          break;
      }
    }
  }
  return SYS_OK;
}

// Tell whoever started this about a partition. Gives up the channel if it works.
static int announce(uint32_t number, uint32_t channel) {
  const struct blk_partition message = {.number = number};
  return sys_channel_write(PARTD_SLOT_PARTITIONS, &message, sizeof(message),
                           &channel, 1);
}

static int open_partition(const struct table_entry* entry, uint32_t wake) {
  struct partition* partition = &partitions[partition_count];
  uint32_t client;
  int err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &client,
                               &partition->channel);
  if (err != SYS_OK) {
    return err;
  }
  err = sys_channel_bind(partition->channel,
                         SIGNAL_READABLE | SIGNAL_WRITABLE | SIGNAL_PEER_CLOSED,
                         wake, 1ULL << partition_count);
  if (err == SYS_OK) {
    err = announce(entry->number, client);
  }
  if (err != SYS_OK) {
    sys_cap_delete(client);
    sys_cap_delete(partition->channel);
    return err;
  }
  partition->entry = *entry;
  ++partition_count;
  ++open_count;
  return SYS_OK;
}

static int serve_partitions(const struct table_entry* entries, size_t count) {
  uint32_t wake;
  int err = sys_notification_create(CAP_SLOT_ANY, &wake);
  for (size_t i = 0; err == SYS_OK && i < count; ++i) {
    log_line("partd: partition %u, %u MiB", entries[i].number,
             (unsigned)(entries[i].count / 2048));
    err = open_partition(&entries[i], wake);
  }
  // Those which have been announced are served even if others failed.
  if (err != SYS_OK) {
    log_line("partd: cannot offer every partition (error -%u)", (unsigned)-err);
  }
  sys_cap_delete(PARTD_SLOT_PARTITIONS);
  return open_count != 0 ? run(wake) : err;
}

static int start(void) {
  static struct table_entry entries[MAX_PARTITIONS];
  size_t count = 0;
  size_t skipped = 0;
  int status = blk_get_info(PARTD_SLOT_DISK, &disk);
  if (status != BLK_OK) {
    log_line("partd: disk is not available (error -%u)", (unsigned)-status);
    return SYS_OK;
  }
  switch (read_table(entries, &count, &skipped)) {
    case TABLE_FOUND:
      break;
    case TABLE_NONE:
      // Nothing has to be translated, so the client can talk to the disk itself.
      return announce(BLK_WHOLE_DISK, PARTD_SLOT_DISK);
    case TABLE_DAMAGED:
      log_line("partd: partition table is damaged");
      return SYS_OK;
    case TABLE_UNREADABLE:
      log_line("partd: cannot read the partition table");
      return SYS_OK;
  }
  if (skipped != 0) {
    log_line("partd: %u partitions cannot be used", (unsigned)skipped);
  }
  return serve_partitions(entries, count);
}

int main(void) {
  int err = start();
  if (err != SYS_OK) {
    log_line("partd: stopped (error -%u)", (unsigned)-err);
  }
  // Exiting does not close these, so tell the clients and the driver.
  for (size_t i = 0; i < partition_count; ++i) {
    if (partitions[i].channel != CAP_SLOT_NULL) {
      sys_cap_delete(partitions[i].channel);
    }
  }
  sys_cap_delete(PARTD_SLOT_PARTITIONS);
  sys_cap_delete(PARTD_SLOT_DISK);
  return err != SYS_OK;
}
