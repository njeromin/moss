#include "cache.h"

#include <stdbool.h>
#include <string.h>
#include <syscall.h>
#include <vm.h>
#include <blk/client.h>
#include <fsd/protocol.h>

#define ENTRY_COUNT 64

struct entry {
  bool valid;
  uint64_t number;     // Position on the disk, in units.
  uint64_t last_used;  // Value of the clock.
};

static struct entry entries[ENTRY_COUNT];
static uint64_t clock;
static uint32_t disk;
static uint32_t buffer;
static uint64_t size;
static uint32_t max_transfer;
// Size of an entry, a power of two and a multiple of the disk's block size.
static size_t unit;
static const uint8_t* contents;

int cache_open(uint32_t channel, uint64_t* disk_size) {
  struct blk_info info;
  if (blk_get_info(channel, &info) != BLK_OK) {
    return FSD_ERR_IO;
  }
  disk = channel;
  size = info.sectors * BLK_SECTOR_SIZE;
  max_transfer = info.max_transfer;
  unit = info.block_size > FRAME_SIZE ? info.block_size : FRAME_SIZE;

  uint32_t frame;
  if (sys_frame_alloc(ENTRY_COUNT * unit / FRAME_SIZE, CAP_SLOT_ANY, &frame) !=
      SYS_OK) {
    return FSD_ERR_NO_SPACE;
  }
  // Only the disk writes to it.
  void* address;
  bool ok = vm_map(frame, 0, MAP_TO_END, PROT_READ, &address) == SYS_OK &&
            blk_attach(disk, frame, true, &buffer) == BLK_OK;
  sys_cap_delete(frame);
  if (!ok) {
    return FSD_ERR_NO_SPACE;
  }
  contents = address;
  *disk_size = size;
  return FSD_SUCCESS;
}

static int fill(size_t index, uint64_t number) {
  uint64_t start = number * unit;
  // The disk may end inside the last unit.
  uint64_t length = size - start < unit ? size - start : unit;
  for (uint64_t done = 0; done < length;) {
    uint64_t count =
        length - done < max_transfer ? length - done : max_transfer;
    if (blk_read(disk, (start + done) / BLK_SECTOR_SIZE, buffer,
                 index * unit + done, (uint32_t)count) != BLK_OK) {
      return FSD_ERR_IO;
    }
    done += count;
  }
  return FSD_SUCCESS;
}

// Find a unit of the disk, replacing the least recently used one if necessary.
static int find(uint64_t number, size_t* index) {
  size_t oldest = 0;
  for (size_t i = 0; i < ENTRY_COUNT; ++i) {
    if (entries[i].valid && entries[i].number == number) {
      entries[i].last_used = ++clock;
      *index = i;
      return FSD_SUCCESS;
    }
    // Unused entries have never been used.
    if (entries[i].last_used < entries[oldest].last_used) {
      oldest = i;
    }
  }
  struct entry* entry = &entries[oldest];
  entry->valid = false;
  entry->last_used = 0;
  int err = fill(oldest, number);
  if (err == FSD_SUCCESS) {
    *entry = (struct entry){true, number, ++clock};
    *index = oldest;
  }
  return err;
}

int cache_read(uint64_t offset, void* out, size_t length) {
  if (offset > size || length > size - offset) {
    return FSD_ERR_INVALID_ARG;
  }
  uint8_t* bytes = out;
  while (length != 0) {
    size_t index;
    int err = find(offset / unit, &index);
    if (err != FSD_SUCCESS) {
      return err;
    }
    size_t start = offset % unit;
    size_t count = unit - start < length ? unit - start : length;
    memcpy(bytes, contents + index * unit + start, count);
    bytes += count;
    offset += count;
    length -= count;
  }
  return FSD_SUCCESS;
}
