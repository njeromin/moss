#include <fsd/cache.h>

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
static uint32_t disk_block;  // Writes cover whole ones.
// Size of an entry, a power of two and a multiple of the disk's block size.
static size_t unit;
static uint8_t* contents;

int cache_open(uint32_t channel, uint64_t* disk_size, bool* read_only) {
  struct blk_info info;
  if (blk_get_info(channel, &info) != BLK_OK) {
    return FSD_ERR_IO;
  }
  disk = channel;
  size = info.sectors * BLK_SECTOR_SIZE;
  max_transfer = info.max_transfer;
  disk_block = info.block_size;
  unit = info.block_size > FRAME_SIZE ? info.block_size : FRAME_SIZE;

  uint32_t frame;
  if (sys_frame_alloc(ENTRY_COUNT * unit / FRAME_SIZE, CAP_SLOT_ANY, &frame) !=
      SYS_OK) {
    return FSD_ERR_NO_SPACE;
  }
  void* address;
  bool ok = vm_map(frame, 0, MAP_TO_END, PROT_READ | PROT_WRITE, &address) ==
                SYS_OK &&
            blk_attach(disk, frame, true, &buffer) == BLK_OK;
  sys_cap_delete(frame);
  if (!ok) {
    return FSD_ERR_NO_SPACE;
  }
  contents = address;
  *disk_size = size;
  *read_only = info.read_only;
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

// Find a unit of the disk, replacing the least recently used one if necessary. Its
// contents are not read if all of them will be replaced.
static int find(uint64_t number, bool replace, size_t* index) {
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
  int err = replace ? FSD_SUCCESS : fill(oldest, number);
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
    int err = find(offset / unit, false, &index);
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

// Write part of a unit, extended to whole blocks of the disk.
static int store(size_t index, uint64_t number, size_t start, size_t count) {
  size_t end = (start + count + disk_block - 1) / disk_block * disk_block;
  start -= start % disk_block;
  while (start < end) {
    size_t length = end - start < max_transfer ? end - start : max_transfer;
    if (blk_write(disk, (number * unit + start) / BLK_SECTOR_SIZE, buffer,
                  index * unit + start, (uint32_t)length) != BLK_OK) {
      return FSD_ERR_IO;
    }
    start += length;
  }
  return FSD_SUCCESS;
}

int cache_write(uint64_t offset, const void* data, size_t length) {
  if (offset > size || length > size - offset) {
    return FSD_ERR_INVALID_ARG;
  }
  const uint8_t* bytes = data;
  while (length != 0) {
    uint64_t number = offset / unit;
    size_t start = offset % unit;
    size_t count = unit - start < length ? unit - start : length;
    size_t index;
    int err = find(number, count == unit, &index);
    if (err != FSD_SUCCESS) {
      return err;
    }
    memcpy(contents + index * unit + start, bytes, count);
    err = store(index, number, start, count);
    if (err != FSD_SUCCESS) {
      // It may not be what the disk has any more.
      entries[index].valid = false;
      entries[index].last_used = 0;
      return err;
    }
    bytes += count;
    offset += count;
    length -= count;
  }
  return FSD_SUCCESS;
}

int cache_flush(void) {
  return blk_flush(disk) == BLK_OK ? FSD_SUCCESS : FSD_ERR_IO;
}
