#include "blk_test.h"

#include <string.h>
#include <syscall.h>
#include <vm.h>

// Free address in this process.
#define DATA_FRAMES 512
#define DATA_SIZE (DATA_FRAMES * FRAME_SIZE)
#define SECTOR_WORDS (BLK_SECTOR_SIZE / sizeof(uint32_t))

// These match tests/boot/test_disk.py.
#define MAGIC "OS TEST DISK v1"
#define WRITE_SECTOR 1024
#define WRITE_SECTORS 128

#define CLEAN_SECTOR 2048
#define CLEAN_SECTORS 1024

#define MANY_REQUESTS 256
#define BUFFER_LIMIT 16
#define SHORT_WAIT 50000000ULL
#define LONG_WAIT 5000000000ULL

static uint32_t disk;
static uint32_t frame;
static uint32_t buffer;
static void* data;
static uint64_t sectors;
static uint32_t max_transfer;
// The block size of the disk, in bytes and in sectors.
static uint32_t block;
static uint32_t block_sectors;

static uint32_t pattern(uint64_t sector, uint32_t word) {
  return ((uint32_t)sector * 0x9e3779b1u) ^ (word * 0x01000193u);
}

static uint32_t* data_at(size_t offset) {
  return (uint32_t*)((uint8_t*)data + offset);
}

// Whether memory holds what a number of sectors should. Written ones are
// inverted.
static bool holds(size_t offset, uint64_t sector, uint32_t count,
                  bool inverted) {
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t* words = data_at(offset + i * BLK_SECTOR_SIZE);
    for (uint32_t j = 0; j < SECTOR_WORDS; ++j) {
      uint32_t value = pattern(sector + i, j);
      if (words[j] != (inverted ? ~value : value)) {
        return false;
      }
    }
  }
  return true;
}

static int test_read(void) {
  uint32_t first = 5 * block_sectors;
  if (blk_read(disk, first, buffer, 3 * block, block) != BLK_OK ||
      !holds(3 * block, first, block_sectors, false) ||
      data_at(4 * block)[0] != 0) {
    return 3;
  }
  // The largest transfer, and the last block.
  uint32_t length = max_transfer < CLEAN_SECTORS * BLK_SECTOR_SIZE
                        ? max_transfer
                        : CLEAN_SECTORS * BLK_SECTOR_SIZE;
  return blk_read(disk, CLEAN_SECTOR, buffer, 0, max_transfer) == BLK_OK &&
                 holds(0, CLEAN_SECTOR, length / BLK_SECTOR_SIZE, false) &&
                 blk_read(disk, sectors - block_sectors, buffer, 0, block) ==
                     BLK_OK &&
                 holds(0, sectors - block_sectors, block_sectors, false)
             ? 0
             : 3;
}

static int test_write(void) {
  const uint32_t size = WRITE_SECTORS * BLK_SECTOR_SIZE;
  for (uint32_t i = 0; i < WRITE_SECTORS; ++i) {
    for (uint32_t j = 0; j < SECTOR_WORDS; ++j) {
      data_at(i * BLK_SECTOR_SIZE)[j] = ~pattern(WRITE_SECTOR + i, j);
    }
  }
  // In two parts, in case the disk has a low limit.
  uint32_t half = size / 2;
  if (blk_write(disk, WRITE_SECTOR, buffer, 0, half) != BLK_OK ||
      blk_write(disk, WRITE_SECTOR + WRITE_SECTORS / 2, buffer, half, half) !=
          BLK_OK ||
      blk_flush(disk) != BLK_OK ||
      blk_read(disk, WRITE_SECTOR, buffer, size, half) != BLK_OK ||
      blk_read(disk, WRITE_SECTOR + WRITE_SECTORS / 2, buffer, size + half,
               half) != BLK_OK ||
      !holds(size, WRITE_SECTOR, WRITE_SECTORS, true)) {
    return 4;
  }
  // Its neighbours are unchanged.
  uint32_t before = WRITE_SECTOR - block_sectors;
  uint32_t after = WRITE_SECTOR + WRITE_SECTORS;
  return blk_read(disk, before, buffer, 0, block) == BLK_OK &&
                 holds(0, before, block_sectors, false) &&
                 blk_read(disk, after, buffer, 0, block) == BLK_OK &&
                 holds(0, after, block_sectors, false)
             ? 0
             : 4;
}

static uint64_t many_sector(uint32_t i) {
  return block_sectors * (1 + (i * 37) % (WRITE_SECTOR / block_sectors - 1));
}

// Send requests without reading any replies, until the driver can take no more.
// Nothing may be lost, and every request must be answered once.
static int test_many(void) {
  static bool answered[MANY_REQUESTS];
  memset(answered, 0, sizeof(answered));
  memset(data_at(0), 0, MANY_REQUESTS * block);
  uint32_t sent = 0;
  while (sent < MANY_REQUESTS) {
    const struct blk_request request = {
        .id = sent,
        .operation = BLK_OP_READ,
        .buffer = buffer,
        .sector = many_sector(sent),
        .offset = sent * block,
        .length = block,
    };
    int status = blk_submit(disk, &request);
    if (status == BLK_OK) {
      ++sent;
    } else if (status != BLK_ERR_WOULD_BLOCK) {
      return 5;
    } else if (sys_object_wait_one(disk, SIGNAL_WRITABLE, SHORT_WAIT, NULL) !=
               SYS_OK) {
      break;
    }
  }
  // Full channels in both directions, and requests held by the driver.
  if (sent <= 128 || sent == MANY_REQUESTS) {
    return 6;
  }
  for (uint32_t i = 0; i < sent; ++i) {
    struct blk_reply reply;
    if (blk_receive(disk, LONG_WAIT, &reply) != BLK_OK ||
        reply.status != BLK_OK || reply.id >= sent || answered[reply.id] ||
        !holds(reply.id * block, many_sector((uint32_t)reply.id), block_sectors,
               false)) {
      return 7;
    }
    answered[reply.id] = true;
  }
  struct blk_reply reply;
  return blk_receive(disk, 0, &reply) == BLK_ERR_WOULD_BLOCK ? 0 : 7;
}

static bool rejects(uint64_t sector, uint32_t from, uint64_t offset,
                    uint32_t length) {
  return blk_read(disk, sector, from, offset, length) == BLK_ERR_INVALID;
}

static bool rejects_message(const void* message, size_t size, uint32_t cap) {
  struct blk_reply reply;
  return sys_channel_write(disk, message, size, &cap, cap != CAP_SLOT_NULL) ==
             SYS_OK &&
         blk_receive(disk, LONG_WAIT, &reply) == BLK_OK &&
         reply.status == BLK_ERR_INVALID;
}

static int test_invalid(void) {
  const uint32_t size = block;
  if (!rejects(sectors, buffer, 0, size) ||
      !rejects(sectors - block_sectors, buffer, 0, 2 * size) ||
      !rejects(0 - (uint64_t)block_sectors, buffer, 0, size) ||
      !rejects(0, buffer, DATA_SIZE, size) ||
      !rejects(0, buffer, DATA_SIZE - size, 2 * size) ||
      !rejects(0, buffer, UINT64_MAX - size + 1, 2 * size) ||
      !rejects(0, buffer, 0, 0) || !rejects(0, buffer, 0, size - 1) ||
      !rejects(0, buffer, 0, size + size / 2) ||
      !rejects(0, buffer, 0, max_transfer + size) ||
      !rejects(0, buffer + 1, 0, size) || !rejects(0, UINT32_MAX, 0, size)) {
    return 8;
  }
  // Only disks with larger blocks have sectors which are not aligned.
  if (block_sectors > 1 && !rejects(1, buffer, 0, size)) {
    return 8;
  }
  const struct blk_request unknown = {.operation = 99};
  const struct blk_request no_frame = {.operation = BLK_OP_ATTACH};
  const struct blk_request extra = {.operation = BLK_OP_INFO};
  static const uint8_t large[CHANNEL_MAX_MESSAGE_BYTES];
  uint32_t copy;
  uint32_t not_a_frame;
  if (!rejects_message(&unknown, sizeof(unknown), CAP_SLOT_NULL) ||
      !rejects_message(&no_frame, sizeof(no_frame), CAP_SLOT_NULL) ||
      !rejects_message(&unknown, 7, CAP_SLOT_NULL) ||
      !rejects_message(large, sizeof(large), CAP_SLOT_NULL) ||
      sys_cap_copy(frame, CAP_SLOT_CNODE, CAP_SLOT_ANY, 0, 0, &copy) !=
          SYS_OK ||
      !rejects_message(&extra, sizeof(extra), copy) ||
      sys_notification_create(CAP_SLOT_ANY, &not_a_frame) != SYS_OK ||
      !rejects_message(&no_frame, sizeof(no_frame), not_a_frame)) {
    return 9;
  }
  return 0;
}

static int test_buffers(bool read_only_disk) {
  // The disk cannot write to memory which was shared read-only.
  uint32_t constant;
  if (blk_attach(disk, frame, false, &constant) != BLK_OK ||
      blk_read(disk, block_sectors, constant, 0, block) != BLK_ERR_INVALID) {
    return 10;
  }
  // Rewriting what the block already holds keeps the image as it was.
  if (blk_read(disk, 9 * block_sectors, buffer, 0, block) != BLK_OK ||
      blk_write(disk, 9 * block_sectors, constant, 0, block) !=
          (read_only_disk ? BLK_ERR_READ_ONLY : BLK_OK) ||
      blk_detach(disk, constant) != BLK_OK ||
      blk_detach(disk, constant) != BLK_ERR_INVALID ||
      blk_write(disk, 9 * block_sectors, constant, 0, block) !=
          BLK_ERR_INVALID) {
    return 11;
  }

  // Buffers can be used up, and are all given back. One is already in use.
  uint32_t numbers[BUFFER_LIMIT];
  for (int round = 0; round < 5; ++round) {
    for (uint32_t i = 0; i < BUFFER_LIMIT - 1; ++i) {
      if (blk_attach(disk, frame, true, &numbers[i]) != BLK_OK) {
        return 12;
      }
    }
    if (blk_attach(disk, frame, true, &numbers[BUFFER_LIMIT - 1]) !=
        BLK_ERR_NO_RESOURCES) {
      return 12;
    }
    for (uint32_t i = 0; i < BUFFER_LIMIT - 1; ++i) {
      if (blk_detach(disk, numbers[i]) != BLK_OK) {
        return 12;
      }
    }
  }
  return 0;
}

// The stress test sends random requests, several at a time, and keeps track of
// what each sector should hold: its pattern plus a multiple of its version. It
// leaves the versions on the disk, so that test_disk.py can check the result too.
#define STRESS_SECTOR 4096
#define STRESS_SECTORS 2048
#define VERSION_SECTOR 3072
#define VERSION_FACTOR 0x85ebca6bu
#define STRESS_REQUESTS 1000
#define STRESS_SLOTS 32
#define STRESS_MAX_SECTORS 64
// Room for the largest request at any offset in a page, with words around it to
// show whether the device goes outside.
#define STRESS_SLOT_SIZE (STRESS_MAX_SECTORS * BLK_SECTOR_SIZE + 2 * FRAME_SIZE)
#define GUARD 0xfeedf00du

_Static_assert(STRESS_SLOTS* STRESS_SLOT_SIZE <= DATA_SIZE, "slots fit");

struct stress_slot {
  bool active;
  uint32_t operation;
  uint32_t first;  // Within the area.
  uint32_t count;
  size_t offset;
};

static struct stress_slot slots[STRESS_SLOTS];
static uint32_t versions[STRESS_SECTORS];
// Requests using each sector. Only reads may share one, as the order of
// requests is not defined.
static uint8_t readers[STRESS_SECTORS];
static bool writing[STRESS_SECTORS];

static uint32_t next_random(void) {
  static uint32_t state = 0x2545f491;
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

static uint32_t stress_word(uint32_t index, uint32_t word) {
  return pattern(STRESS_SECTOR + index, word) +
         versions[index] * VERSION_FACTOR;
}

static bool stress_conflicts(const struct stress_slot* slot) {
  for (uint32_t i = slot->first; i < slot->first + slot->count; ++i) {
    if (writing[i] || (slot->operation == BLK_OP_WRITE && readers[i] != 0)) {
      return true;
    }
  }
  return false;
}

// Try to start a random request. It may conflict with others.
static int stress_start(uint32_t number) {
  static uint32_t version;
  struct stress_slot* slot = &slots[number];
  uint32_t choice = next_random() % 20;
  uint32_t max_blocks = STRESS_MAX_SECTORS / block_sectors;
  if (max_blocks > max_transfer / block) {
    max_blocks = max_transfer / block;
  }
  uint32_t area_blocks = STRESS_SECTORS / block_sectors;
  uint32_t blocks = 1 + next_random() % max_blocks;
  slot->operation = choice == 0   ? BLK_OP_FLUSH
                    : choice < 10 ? BLK_OP_READ
                                  : BLK_OP_WRITE;
  slot->first = next_random() % (area_blocks - blocks + 1) * block_sectors;
  slot->count = slot->operation == BLK_OP_FLUSH ? 0 : blocks * block_sectors;
  slot->offset =
      number * STRESS_SLOT_SIZE + 4 + next_random() % (FRAME_SIZE / 4) * 4;
  if (stress_conflicts(slot)) {
    return 0;
  }

  uint32_t* words = data_at(slot->offset);
  words[-1] = GUARD;
  words[slot->count * SECTOR_WORDS] = GUARD;
  for (uint32_t i = 0; i < slot->count; ++i) {
    uint32_t index = slot->first + i;
    if (slot->operation == BLK_OP_WRITE) {
      writing[index] = true;
      versions[index] = ++version;
    } else {
      ++readers[index];
    }
    for (uint32_t j = 0; j < SECTOR_WORDS; ++j) {
      // Reads start with something else in memory.
      uint32_t value = stress_word(index, j);
      words[i * SECTOR_WORDS + j] =
          slot->operation == BLK_OP_WRITE ? value : ~value;
    }
  }
  const struct blk_request request = {
      .id = number,
      .operation = slot->operation,
      .buffer = buffer,
      .sector = STRESS_SECTOR + slot->first,
      .offset = slot->offset,
      .length = slot->count * BLK_SECTOR_SIZE,
  };
  slot->active = true;
  return blk_submit(disk, &request) == BLK_OK ? 1 : -1;
}

static bool stress_finish(void) {
  struct blk_reply reply;
  if (blk_receive(disk, LONG_WAIT, &reply) != BLK_OK ||
      reply.status != BLK_OK || reply.id >= STRESS_SLOTS ||
      !slots[reply.id].active) {
    return false;
  }
  struct stress_slot* slot = &slots[reply.id];
  slot->active = false;
  // Writes must leave memory as it was, so check both.
  const uint32_t* words = data_at(slot->offset);
  for (uint32_t i = 0; i < slot->count; ++i) {
    uint32_t index = slot->first + i;
    for (uint32_t j = 0; j < SECTOR_WORDS; ++j) {
      if (words[i * SECTOR_WORDS + j] != stress_word(index, j)) {
        return false;
      }
    }
    if (slot->operation == BLK_OP_WRITE) {
      writing[index] = false;
    } else {
      --readers[index];
    }
  }
  return words[-1] == GUARD && words[slot->count * SECTOR_WORDS] == GUARD;
}

static int test_stress(void) {
  memset(slots, 0, sizeof(slots));
  memset(versions, 0, sizeof(versions));
  memset(readers, 0, sizeof(readers));
  memset(writing, 0, sizeof(writing));
  uint32_t active = 0;
  for (uint32_t started = 0; started < STRESS_REQUESTS || active != 0;) {
    // Vary how many requests are outstanding.
    uint32_t limit =
        started < STRESS_REQUESTS ? 1 + next_random() % STRESS_SLOTS : 0;
    for (uint32_t i = 0; i < STRESS_SLOTS && active < limit; ++i) {
      if (!slots[i].active) {
        int result = stress_start(i);
        if (result < 0) {
          return 14;
        }
        active += result;
        started += result;
      }
    }
    if (active != 0) {
      if (!stress_finish()) {
        return 15;
      }
      --active;
    }
  }
  memcpy(data_at(0), versions, sizeof(versions));
  uint32_t half = sizeof(versions) / 2;
  return blk_write(disk, VERSION_SECTOR, buffer, 0, half) == BLK_OK &&
                 blk_write(disk, VERSION_SECTOR + half / BLK_SECTOR_SIZE,
                           buffer, half, half) == BLK_OK &&
                 blk_flush(disk) == BLK_OK
             ? 0
             : 16;
}

int blk_test(uint32_t channel, const struct blk_info* info,
             bool* is_test_disk) {
  disk = channel;
  sectors = info->sectors;
  max_transfer = info->max_transfer;
  block = info->block_size;
  block_sectors = block / BLK_SECTOR_SIZE;
  *is_test_disk = false;
  if (sys_frame_alloc(DATA_FRAMES, CAP_SLOT_ANY, &frame) != SYS_OK ||
      vm_map(frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &data) != SYS_OK ||
      blk_attach(disk, frame, true, &buffer) != BLK_OK) {
    return 1;
  }
  int failed_step = 0;
  if (sectors != 0) {
    if (blk_read(disk, 0, buffer, 0, block) != BLK_OK) {
      return 2;
    }
    *is_test_disk = memcmp(data_at(0), MAGIC, sizeof(MAGIC)) == 0;
  }
  if (*is_test_disk) {
    failed_step = test_read();
    if (failed_step == 0 && !info->read_only) {
      failed_step = test_write();
    }
    if (failed_step == 0) {
      failed_step = test_many();
    }
    if (failed_step == 0) {
      failed_step = test_invalid();
    }
    if (failed_step == 0) {
      failed_step = test_buffers(info->read_only);
    }
    if (failed_step == 0 && !info->read_only) {
      failed_step = test_stress();
    }
  }
  if (blk_detach(disk, buffer) != BLK_OK && failed_step == 0) {
    failed_step = 13;
  }
  vm_unmap(data, DATA_SIZE);
  sys_cap_delete(frame);
  return failed_step;
}
