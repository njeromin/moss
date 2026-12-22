#include "blk_test.h"

#include <string.h>
#include <syscall.h>

// Free address in initd.
#define DATA_VADDR 0x13000000ULL
#define DATA_FRAMES 64
#define DATA_SIZE (DATA_FRAMES * FRAME_SIZE)
#define SECTOR_WORDS (BLK_SECTOR_SIZE / sizeof(uint32_t))

// These match tests/boot/test_disk.py.
#define MAGIC "OS TEST DISK v1"
#define WRITE_SECTOR 1024
#define WRITE_SECTORS 128

#define MANY_REQUESTS 256
#define BUFFER_LIMIT 16
#define SHORT_WAIT 50000000ULL
#define LONG_WAIT 5000000000ULL

static uint32_t disk;
static uint32_t frame;
static uint32_t buffer;
static uint64_t sectors;

static uint32_t pattern(uint64_t sector, uint32_t word) {
  return ((uint32_t)sector * 0x9e3779b1u) ^ (word * 0x01000193u);
}

static uint32_t* data_at(size_t offset) {
  return (uint32_t*)(DATA_VADDR + offset);
}

// Whether memory holds what a sector should. Written ones are inverted.
static bool holds(size_t offset, uint64_t sector, bool inverted) {
  for (uint32_t i = 0; i < SECTOR_WORDS; ++i) {
    uint32_t value = pattern(sector, i);
    if (data_at(offset)[i] != (inverted ? ~value : value)) {
      return false;
    }
  }
  return true;
}

static int test_read(void) {
  const uint32_t count = 200;
  if (blk_read(disk, 5, buffer, 3 * BLK_SECTOR_SIZE, BLK_SECTOR_SIZE) !=
          BLK_OK ||
      !holds(3 * BLK_SECTOR_SIZE, 5, false) ||
      data_at(4 * BLK_SECTOR_SIZE)[0] != 0 ||
      blk_read(disk, 7, buffer, 0, count * BLK_SECTOR_SIZE) != BLK_OK) {
    return 3;
  }
  for (uint32_t i = 0; i < count; ++i) {
    if (!holds(i * BLK_SECTOR_SIZE, 7 + i, false)) {
      return 3;
    }
  }
  // The last sector exists.
  return blk_read(disk, sectors - 1, buffer, 0, BLK_SECTOR_SIZE) == BLK_OK &&
                 holds(0, sectors - 1, false)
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
  if (blk_write(disk, WRITE_SECTOR, buffer, 0, size) != BLK_OK ||
      blk_flush(disk) != BLK_OK ||
      blk_read(disk, WRITE_SECTOR, buffer, size, size) != BLK_OK) {
    return 4;
  }
  for (uint32_t i = 0; i < WRITE_SECTORS; ++i) {
    if (!holds(size + i * BLK_SECTOR_SIZE, WRITE_SECTOR + i, true)) {
      return 4;
    }
  }
  // Its neighbours are unchanged.
  return blk_read(disk, WRITE_SECTOR - 1, buffer, 0, BLK_SECTOR_SIZE) ==
                     BLK_OK &&
                 holds(0, WRITE_SECTOR - 1, false) &&
                 blk_read(disk, WRITE_SECTOR + WRITE_SECTORS, buffer, 0,
                          BLK_SECTOR_SIZE) == BLK_OK &&
                 holds(0, WRITE_SECTOR + WRITE_SECTORS, false)
             ? 0
             : 4;
}

static uint64_t many_sector(uint32_t i) {
  return 1 + (i * 37) % (WRITE_SECTOR - 1);
}

// Send requests without reading any replies, until the driver can take no more.
// Nothing may be lost, and every request must be answered once.
static int test_many(void) {
  static bool answered[MANY_REQUESTS];
  memset(answered, 0, sizeof(answered));
  memset(data_at(0), 0, MANY_REQUESTS * BLK_SECTOR_SIZE);
  uint32_t sent = 0;
  while (sent < MANY_REQUESTS) {
    const struct blk_request request = {
        .id = sent,
        .operation = BLK_OP_READ,
        .buffer = buffer,
        .sector = many_sector(sent),
        .offset = sent * BLK_SECTOR_SIZE,
        .length = BLK_SECTOR_SIZE,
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
        !holds(reply.id * BLK_SECTOR_SIZE, many_sector((uint32_t)reply.id),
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
  const uint32_t size = BLK_SECTOR_SIZE;
  if (!rejects(sectors, buffer, 0, size) ||
      !rejects(sectors - 1, buffer, 0, 2 * size) ||
      !rejects(UINT64_MAX, buffer, 0, size) ||
      !rejects(0, buffer, DATA_SIZE, size) ||
      !rejects(0, buffer, DATA_SIZE - size, 2 * size) ||
      !rejects(0, buffer, UINT64_MAX - size + 1, 2 * size) ||
      !rejects(0, buffer, 0, 0) || !rejects(0, buffer, 0, size - 1) ||
      !rejects(0, buffer, 0, BLK_MAX_TRANSFER + size) ||
      !rejects(0, buffer + 1, 0, size) || !rejects(0, UINT32_MAX, 0, size)) {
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
      blk_read(disk, 1, constant, 0, BLK_SECTOR_SIZE) != BLK_ERR_INVALID) {
    return 10;
  }
  // Rewriting what the sector already holds keeps the image as it was.
  if (blk_read(disk, 9, buffer, 0, BLK_SECTOR_SIZE) != BLK_OK ||
      blk_write(disk, 9, constant, 0, BLK_SECTOR_SIZE) !=
          (read_only_disk ? BLK_ERR_READ_ONLY : BLK_OK) ||
      blk_detach(disk, constant) != BLK_OK ||
      blk_detach(disk, constant) != BLK_ERR_INVALID ||
      blk_write(disk, 9, constant, 0, BLK_SECTOR_SIZE) != BLK_ERR_INVALID) {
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

int blk_test(uint32_t channel, const struct blk_info* info,
             bool* is_test_disk) {
  disk = channel;
  sectors = info->sectors;
  *is_test_disk = false;
  if (sys_frame_alloc(DATA_FRAMES, CAP_SLOT_ANY, &frame) != SYS_OK ||
      sys_vspace_map(CAP_SLOT_VSPACE, frame, DATA_VADDR, 0, MAP_TO_END,
                     PROT_READ | PROT_WRITE) != SYS_OK ||
      blk_attach(disk, frame, true, &buffer) != BLK_OK) {
    return 1;
  }
  int failed_step = 0;
  if (sectors != 0) {
    if (blk_read(disk, 0, buffer, 0, BLK_SECTOR_SIZE) != BLK_OK) {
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
  }
  if (blk_detach(disk, buffer) != BLK_OK && failed_step == 0) {
    failed_step = 13;
  }
  sys_vspace_unmap(CAP_SLOT_VSPACE, DATA_VADDR, DATA_SIZE);
  sys_cap_delete(frame);
  return failed_step;
}
