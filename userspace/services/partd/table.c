#include "table.h"

#include <string.h>
#include <blk/protocol.h>

#define MBR_ENTRY_COUNT 4
#define MBR_TYPE_EMPTY 0x00
#define MBR_TYPE_GPT 0xee

struct mbr_entry {
  uint8_t status;
  uint8_t unused1[3];
  uint8_t type;
  uint8_t unused2[3];
  uint8_t first[4];  // Not aligned on the disk.
  uint8_t count[4];
};

struct mbr {
  uint8_t code[446];
  struct mbr_entry entries[MBR_ENTRY_COUNT];
  uint8_t signature[2];
};

_Static_assert(sizeof(struct mbr) == 512, "matches the disk");

struct gpt_header {
  char signature[8];
  uint32_t revision;
  uint32_t size;
  uint32_t checksum;  // Of the header, with zero in its place.
  uint32_t reserved;
  uint64_t block;  // Where this copy is.
  uint64_t other_block;
  uint64_t first_usable;
  uint64_t last_usable;
  uint8_t guid[16];
  uint64_t entries_block;
  uint32_t entry_count;
  uint32_t entry_size;
  uint32_t entries_checksum;
};

#define GPT_HEADER_SIZE 92

_Static_assert(offsetof(struct gpt_header, entries_checksum) + 4 ==
                   GPT_HEADER_SIZE,
               "matches the disk");

struct gpt_entry {
  uint8_t type[16];  // Zero if the entry is not used.
  uint8_t guid[16];
  uint64_t first;
  uint64_t last;  // Belongs to the partition.
  uint64_t attributes;
  uint8_t name[72];
};

_Static_assert(sizeof(struct gpt_entry) == 128, "matches the disk");

// Twice as large as tables usually are.
#define MAX_ENTRIES_SIZE (32 * 1024)

static _Alignas(8) uint8_t block[TABLE_MAX_BLOCK_SIZE];
static _Alignas(8) uint8_t gpt_entries[MAX_ENTRIES_SIZE];

struct result {
  uint32_t sectors_per_block;
  struct table_entry* entries;
  size_t max;
  size_t count;
  size_t skipped;
};

static uint32_t checksum(const uint8_t* data, size_t size) {
  uint32_t crc = 0xffffffff;
  for (size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xedb88320 : 0);
    }
  }
  return ~crc;
}

static uint32_t read_u32(const uint8_t bytes[4]) {
  return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
         (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

// Add a partition, given in blocks which are on the disk. Returns false if it overlaps
// another one, as their users would damage each other's data.
static bool add(struct result* result, uint32_t number, uint64_t first,
                uint64_t count) {
  first *= result->sectors_per_block;
  count *= result->sectors_per_block;
  for (size_t i = 0; i < result->count; ++i) {
    const struct table_entry* other = &result->entries[i];
    if (first < other->first + other->count && other->first < first + count) {
      ++result->skipped;
      return false;
    }
  }
  if (result->count == result->max) {
    ++result->skipped;
    return true;
  }
  result->entries[result->count++] =
      (struct table_entry){.number = number, .first = first, .count = count};
  return true;
}

// Read one copy of a GPT. This is TABLE_DAMAGED if it cannot be used.
static enum table_result read_gpt(uint64_t header_block, uint64_t block_count,
                                  uint32_t block_size, struct result* result) {
  if (!table_read_disk(header_block, block, block_size)) {
    return TABLE_UNREADABLE;
  }
  struct gpt_header header;
  memcpy(&header, block, sizeof(header));
  if (memcmp(header.signature, "EFI PART", sizeof(header.signature)) != 0 ||
      header.size < GPT_HEADER_SIZE || header.size > block_size) {
    return TABLE_DAMAGED;
  }
  memset(block + offsetof(struct gpt_header, checksum), 0,
         sizeof(header.checksum));
  uint64_t size = (uint64_t)header.entry_count * header.entry_size;
  if (checksum(block, header.size) != header.checksum ||
      header.block != header_block || header.last_usable >= block_count ||
      header.entry_size < sizeof(struct gpt_entry) ||
      header.entry_size % 8 != 0 || size > sizeof(gpt_entries)) {
    return TABLE_DAMAGED;
  }
  uint64_t rounded = (size + block_size - 1) / block_size * block_size;
  if (header.entries_block >= block_count ||
      rounded / block_size > block_count - header.entries_block) {
    return TABLE_DAMAGED;
  }
  if (!table_read_disk(header.entries_block, gpt_entries, (size_t)rounded)) {
    return TABLE_UNREADABLE;
  }
  if (checksum(gpt_entries, (size_t)size) != header.entries_checksum) {
    return TABLE_DAMAGED;
  }
  static const uint8_t unused[16];
  for (uint32_t i = 0; i < header.entry_count; ++i) {
    struct gpt_entry entry;
    memcpy(&entry, gpt_entries + (size_t)i * header.entry_size, sizeof(entry));
    if (memcmp(entry.type, unused, sizeof(unused)) == 0) {
      continue;
    }
    if (entry.first < header.first_usable || entry.first > entry.last ||
        entry.last > header.last_usable) {
      ++result->skipped;
    } else {
      add(result, i + 1, entry.first, entry.last - entry.first + 1);
    }
  }
  return TABLE_FOUND;
}

static bool is_extended(uint8_t type) {
  return type == 0x05 || type == 0x0f || type == 0x85;
}

// Filesystems can end their first sector like an MBR too, so any entry which makes no
// sense means that this is not one.
static enum table_result read_mbr(const struct mbr* mbr, uint64_t block_count,
                                  struct result* result) {
  bool any = false;
  for (uint32_t i = 0; i < MBR_ENTRY_COUNT; ++i) {
    const struct mbr_entry* entry = &mbr->entries[i];
    uint64_t first = read_u32(entry->first);
    uint64_t count = read_u32(entry->count);
    if ((entry->status & 0x7f) != 0) {
      return TABLE_NONE;
    }
    if (entry->type == MBR_TYPE_EMPTY) {
      continue;
    }
    if (first == 0 || count == 0 || first >= block_count ||
        count > block_count - first) {
      return TABLE_NONE;
    }
    any = true;
    if (is_extended(entry->type)) {
      ++result->skipped;
    } else if (!add(result, i + 1, first, count)) {
      return TABLE_NONE;
    }
  }
  return any ? TABLE_FOUND : TABLE_NONE;
}

enum table_result table_read(uint64_t block_count, uint32_t block_size,
                             struct table_entry* entries, size_t max_entries,
                             size_t* entry_count, size_t* skipped) {
  *entry_count = 0;
  *skipped = 0;
  // A GPT needs a block for each header and one for the MBR.
  if (block_size < sizeof(struct mbr) || block_size > sizeof(block) ||
      block_count < 3) {
    return TABLE_NONE;
  }
  if (!table_read_disk(0, block, block_size)) {
    return TABLE_UNREADABLE;
  }
  struct mbr mbr;
  memcpy(&mbr, block, sizeof(mbr));
  if (mbr.signature[0] != 0x55 || mbr.signature[1] != 0xaa) {
    return TABLE_NONE;
  }
  struct result result = {.sectors_per_block = block_size / BLK_SECTOR_SIZE,
                          .entries = entries,
                          .max = max_entries};
  bool has_gpt = false;
  for (size_t i = 0; i < MBR_ENTRY_COUNT; ++i) {
    has_gpt = has_gpt || mbr.entries[i].type == MBR_TYPE_GPT;
  }
  enum table_result status;
  if (has_gpt) {
    status = read_gpt(1, block_count, block_size, &result);
    if (status != TABLE_FOUND) {
      // The other copy is at the end.
      enum table_result other =
          read_gpt(block_count - 1, block_count, block_size, &result);
      status = other == TABLE_FOUND ? other : status;
    }
  } else {
    status = read_mbr(&mbr, block_count, &result);
  }
  if (status == TABLE_FOUND) {
    *entry_count = result.count;
    *skipped = result.skipped;
  }
  return status;
}
