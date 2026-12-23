/* Host test of how partd answers its clients, with a fake kernel and disk. Run from the
 repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Itests/partd/include -Iuserspace/services/partd -Iuserspace/libs/libblk/include \
 -idirafter userspace/libs/libmoss/include -Icommon/include \
 tests/partd/partd_test.c -o /tmp/partd_test && /tmp/partd_test
 */
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define main partd_main
#include "../../userspace/services/partd/main.c"
#undef main

#define DISK_SECTORS 1000
#define CLIENTS 2
#define SERVER_SLOT 100
#define FRAME_SLOT 200

// What table.c would find.
static const struct table_entry table[CLIENTS] = {{1, 100, 50}, {3, 150, 200}};

static struct {
  struct blk_request requests[600];
  size_t sent;
  size_t read;
  struct blk_reply replies[600];
  size_t answered;
  size_t room;  // For replies.
  bool closed;
  bool gone;  // The client.
} clients[CLIENTS];

static bool announcing = true;
static size_t announced;
static int waits_when_full;
static struct blk_reply* last;
static bool disk_disconnected;
static bool buffers_used[16];
static uint64_t last_sector;
static uint32_t last_buffer;
static size_t transfers;
static void (*idle)(void);  // Called when partd has nothing to do.

void log_line(const char* format, ...) {
  (void)format;
}

enum table_result table_read(uint64_t block_count, uint32_t block_size,
                             struct table_entry* entries, size_t max_entries,
                             size_t* entry_count, size_t* skip) {
  assert(block_count == DISK_SECTORS && block_size == 512 && max_entries >= 2);
  uint8_t data[512];
  assert(table_read_disk(0, data, sizeof(data)));
  memcpy(entries, table, sizeof(table));
  *entry_count = CLIENTS;
  *skip = 0;
  return TABLE_FOUND;
}

int vm_map(uint32_t slot, size_t offset, size_t size, uint32_t access,
           void** address) {
  (void)slot, (void)offset, (void)size, (void)access;
  *address = calloc(1, READ_BUFFER_SIZE);
  return SYS_OK;
}

int vm_unmap(const volatile void* address, size_t size) {
  (void)size;
  free((void*)address);
  return SYS_OK;
}

int sys_frame_alloc(size_t pages, uint32_t slot, uint32_t* out) {
  (void)pages, (void)slot;
  *out = FRAME_SLOT;
  return SYS_OK;
}

int sys_notification_create(uint32_t slot, uint32_t* out) {
  (void)slot;
  *out = 50;
  return SYS_OK;
}

int sys_channel_create(uint32_t flags, uint32_t a, uint32_t b, uint32_t* out_a,
                       uint32_t* out_b) {
  (void)flags, (void)a, (void)b;
  *out_a = 90;
  *out_b = SERVER_SLOT + (uint32_t)announced;
  return SYS_OK;
}

int sys_channel_bind(uint32_t slot, uint32_t signals, uint32_t notification,
                     uint64_t bits) {
  (void)signals;
  assert(notification == 50 && bits == 1ULL << (slot - SERVER_SLOT));
  return SYS_OK;
}

int sys_cap_delete(uint32_t slot) {
  if (slot == PARTD_SLOT_PARTITIONS) {
    announcing = false;
  } else if (slot >= SERVER_SLOT && slot < SERVER_SLOT + CLIENTS) {
    assert(!clients[slot - SERVER_SLOT].closed);
    clients[slot - SERVER_SLOT].closed = true;
  }
  return SYS_OK;
}

int sys_channel_write(uint32_t slot, const void* data, size_t size,
                      const uint32_t* caps, size_t cap_count) {
  if (slot == PARTD_SLOT_PARTITIONS) {
    const struct blk_partition* message = data;
    assert(announcing && size == sizeof(*message) && cap_count == 1 &&
           caps[0] == 90);
    assert(message->number == table[announced].number);
    ++announced;
    return SYS_OK;
  }
  size_t i = slot - SERVER_SLOT;
  assert(i < CLIENTS && size == sizeof(struct blk_reply) && cap_count == 0);
  if (clients[i].gone) {
    return SYS_ERR_PEER_CLOSED;
  }
  if (clients[i].answered == clients[i].room) {
    ++waits_when_full;
    return SYS_ERR_WOULD_BLOCK;
  }
  last = &clients[i].replies[clients[i].answered++];
  memcpy(last, data, size);
  return SYS_OK;
}

int sys_channel_read(uint32_t slot, void* data, size_t max_size, size_t* size,
                     uint32_t* caps, size_t max_caps, size_t* cap_count) {
  size_t i = slot - SERVER_SLOT;
  assert(i < CLIENTS && max_size >= 4096 && max_caps >= 8);
  if (clients[i].read == clients[i].sent) {
    return clients[i].gone ? SYS_ERR_PEER_CLOSED : SYS_ERR_WOULD_BLOCK;
  }
  const struct blk_request* request = &clients[i].requests[clients[i].read++];
  memcpy(data, request, sizeof(*request));
  *size = sizeof(*request);
  *cap_count = request->operation == BLK_OP_ATTACH;
  // The length says whether it may be written to.
  caps[0] = FRAME_SLOT + request->length;
  return SYS_OK;
}

int sys_notification_wait(uint32_t slot, uint64_t timeout, uint64_t* bits) {
  assert(slot == 50);
  if (timeout != 0) {
    idle();
  }
  *bits = 3;
  return SYS_OK;
}

int blk_get_info(uint32_t channel, struct blk_info* info) {
  assert(channel == PARTD_SLOT_DISK);
  *info = (struct blk_info){DISK_SECTORS, true, 512, 65536};
  return BLK_OK;
}

int blk_attach(uint32_t channel, uint32_t frame, bool writable,
               uint32_t* buffer) {
  assert(channel == PARTD_SLOT_DISK && frame >= FRAME_SLOT);
  if (writable && frame == FRAME_SLOT + 1) {
    return BLK_ERR_INVALID;
  }
  // From the end, so that these differ from the numbers of the clients.
  for (uint32_t i = 16; i-- != 0;) {
    if (!buffers_used[i]) {
      buffers_used[i] = true;
      *buffer = i;
      return BLK_OK;
    }
  }
  return BLK_ERR_NO_RESOURCES;
}

int blk_detach(uint32_t channel, uint32_t buffer) {
  assert(channel == PARTD_SLOT_DISK && buffers_used[buffer]);
  buffers_used[buffer] = false;
  return BLK_OK;
}

static int fake_transfer(uint64_t sector, uint32_t buffer) {
  assert(buffers_used[buffer]);
  last_sector = sector;
  last_buffer = buffer;
  ++transfers;
  return disk_disconnected ? BLK_ERR_DISCONNECTED : BLK_OK;
}

int blk_read(uint32_t channel, uint64_t sector, uint32_t buffer,
             uint64_t offset, uint32_t length) {
  (void)channel, (void)offset, (void)length;
  return fake_transfer(sector, buffer);
}

int blk_write(uint32_t channel, uint64_t sector, uint32_t buffer,
              uint64_t offset, uint32_t length) {
  return blk_read(channel, sector, buffer, offset, length);
}

int blk_flush(uint32_t channel) {
  assert(channel == PARTD_SLOT_DISK);
  return BLK_ERR_IO;
}

static size_t used(void) {
  size_t total = 0;
  for (size_t i = 0; i < 16; ++i) {
    total += buffers_used[i];
  }
  return total;
}

// Each step is one request with the reply to expect. They run one after the other, in
// between which partd is idle.
struct step {
  size_t client;
  struct blk_request request;
  int status;
  uint64_t
      sector;  // Where a transfer has to go, or zero if there may not be any.
};

#define ATTACH(client, result) {client, {.operation = BLK_OP_ATTACH}, result, 0}
#define MOVE(client, op, at, bytes, number, result, target)                    \
  {client,                                                                     \
   {.operation = op, .sector = at, .length = bytes, .buffer = number},         \
   result,                                                                     \
   target}

static const struct step steps[] = {
    MOVE(0, BLK_OP_READ, 0, 512, 0, BLK_ERR_INVALID, 0),  // No buffer yet.
    ATTACH(0, BLK_OK),
    MOVE(0, BLK_OP_READ, 0, 512, 0, BLK_OK, 100),
    MOVE(0, BLK_OP_WRITE, 49, 512, 0, BLK_OK, 149),
    MOVE(0, BLK_OP_READ, 0, 50 * 512, 0, BLK_OK, 100),
    // None of these may reach the next partition, or anything before this one.
    MOVE(0, BLK_OP_READ, 50, 512, 0, BLK_ERR_INVALID, 0),
    MOVE(0, BLK_OP_WRITE, 49, 1024, 0, BLK_ERR_INVALID, 0),
    MOVE(0, BLK_OP_WRITE, 49, 513, 0, BLK_ERR_INVALID, 0),
    MOVE(0, BLK_OP_READ, 0, 51 * 512, 0, BLK_ERR_INVALID, 0),
    MOVE(0, BLK_OP_READ, 0, UINT32_MAX, 0, BLK_ERR_INVALID, 0),
    MOVE(0, BLK_OP_WRITE, UINT64_MAX, 512, 0, BLK_ERR_INVALID, 0),
    MOVE(0, BLK_OP_WRITE, UINT64_MAX - 99, 512, 0, BLK_ERR_INVALID, 0),
    // The buffers of another client do not exist.
    MOVE(1, BLK_OP_READ, 0, 512, 0, BLK_ERR_INVALID, 0),
    MOVE(1, BLK_OP_READ, 0, 512, 15, BLK_ERR_INVALID, 0),
    {1, {.operation = BLK_OP_DETACH, .buffer = 0}, BLK_ERR_INVALID, 0},
    // One which can only be read.
    {1, {.operation = BLK_OP_ATTACH, .length = 1}, BLK_OK, 0},
    MOVE(1, BLK_OP_WRITE, 199, 512, 0, BLK_OK, 349),
    MOVE(1, BLK_OP_READ, 0, 512, UINT32_MAX, BLK_ERR_INVALID, 0),
    ATTACH(0, BLK_OK),
    ATTACH(0, BLK_OK),
    ATTACH(0, BLK_OK),
    ATTACH(0, BLK_ERR_NO_RESOURCES),
    {0, {.operation = BLK_OP_DETACH, .buffer = 2}, BLK_OK, 0},
    {0, {.operation = BLK_OP_DETACH, .buffer = 2}, BLK_ERR_INVALID, 0},
    ATTACH(0, BLK_OK),
    {0, {.operation = BLK_OP_FLUSH}, BLK_ERR_IO, 0},
    {0, {.operation = 99}, BLK_ERR_INVALID, 0},
    {1, {.operation = BLK_OP_INFO}, BLK_OK, 0},
};

#define STEP_COUNT (sizeof(steps) / sizeof(steps[0]))

static void send(size_t client, struct blk_request request) {
  request.id = (uint32_t)clients[client].sent + 1000;
  clients[client].requests[clients[client].sent++] = request;
}

static void next_step(void) {
  static size_t step;
  static size_t transfers_before;
  if (step != 0) {
    const struct step* done = &steps[step - 1];
    assert(last ==
           &clients[done->client].replies[clients[done->client].answered - 1]);
    if (last->status != done->status ||
        last->id != clients[done->client].sent + 999) {
      printf("step %zu: status %d\n", step - 1, last->status);
      exit(1);
    }
    assert(transfers - transfers_before == (done->sector != 0));
    assert(done->sector == 0 || done->sector == last_sector);
  } else {
    assert(announced == CLIENTS && !announcing && used() == 0);
  }
  transfers_before = transfers;
  if (step < STEP_COUNT) {
    send(steps[step].client, steps[step].request);
    ++step;
    return;
  }
  if (step++ == STEP_COUNT) {
    assert(last->sectors == 200 && last->flags == BLK_INFO_READ_ONLY &&
           last->block_size == 512 && last->max_transfer == 65536);
    assert(used() == 5);
    // Only the buffers of a client which has gone are detached. One which does not read
    // replies has to wait, and does not hold up others.
    clients[0].gone = true;
    return;
  }
}

static void finish(void) {
  static int phase;
  switch (phase++) {
    case 0:
      assert(clients[0].closed && !clients[1].closed && used() == 1);
      clients[1].room = clients[1].answered;
      for (int i = 0; i < 100; ++i) {
        send(1, (struct blk_request){.operation = BLK_OP_READ, .length = 512});
      }
      transfers = 0;
      break;
    case 1:
      assert(transfers == 1 && waits_when_full != 0);
      clients[1].room = 600;
      break;
    case 2:
      assert(transfers == 100 && clients[1].answered == clients[1].sent);
      disk_disconnected = true;
      send(1, (struct blk_request){.operation = BLK_OP_READ, .length = 512});
      break;
    default:
      assert(!"it stops with the disk");
  }
}

static void on_idle(void) {
  if (clients[0].gone) {
    finish();
  } else {
    next_step();
  }
}

int main(void) {
  clients[0].room = clients[1].room = 600;
  idle = on_idle;
  assert(partd_main() == 0);
  assert(disk_disconnected && clients[0].closed && clients[1].closed);
  puts("Partition service tests passed.");
  return 0;
}
