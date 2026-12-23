/* Host test of partd's reader for partition tables. Run from the repository root:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Iuserspace/services/partd -Iuserspace/libs/libblk/include -Icommon/include \
 tests/partd/table_test.c userspace/services/partd/table.c common/endian.c \
 -o /tmp/table_test && /tmp/table_test
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "table.h"

#define BLOCKS 4096
#define MAX 8

static uint8_t disk[BLOCKS * 4096];
static uint32_t block_size;
static uint64_t failing = UINT64_MAX;
static struct table_entry entries[MAX];
static size_t count;
static size_t skipped;

bool table_read_disk(uint64_t block, void* out, size_t length) {
  // The reader must check positions itself.
  assert(length % block_size == 0 && block < BLOCKS &&
         length / block_size <= BLOCKS - block);
  if (block == failing) {
    return false;
  }
  memcpy(out, disk + block * block_size, length);
  return true;
}

static enum table_result read_table(void) {
  return table_read(BLOCKS, block_size, entries, MAX, &count, &skipped);
}

static void put(uint64_t at, uint64_t value, size_t size) {
  memcpy(disk + at, &value, size);
}

static uint32_t crc(const uint8_t* data, size_t size) {
  uint32_t value = ~0u;
  while (size-- != 0) {
    value ^= *data++;
    for (int i = 0; i < 8; ++i) {
      value = value & 1 ? value >> 1 ^ 0xedb88320 : value >> 1;
    }
  }
  return ~value;
}

static void put_mbr(int index, uint8_t type, uint32_t first, uint32_t size) {
  uint64_t at = 446 + (uint64_t)index * 16;
  disk[at + 4] = type;
  put(at + 8, first, 4);
  put(at + 12, size, 4);
  disk[510] = 0x55;
  disk[511] = 0xaa;
}

static void seal(uint64_t block, uint64_t entries_block) {
  uint64_t at = block * block_size;
  put(at + 88, crc(disk + entries_block * block_size, 128 * 128), 4);
  put(at + 16, 0, 4);
  put(at + 16, crc(disk + at, 92), 4);
}

static void put_header(uint64_t block, uint64_t entries_block) {
  uint64_t at = block * block_size;
  memcpy(disk + at, "EFI PART", 8);
  put(at + 8, 0x10000, 4);
  put(at + 12, 92, 4);
  put(at + 24, block, 8);
  put(at + 40, 40, 8);
  put(at + 48, BLOCKS - 41, 8);
  put(at + 72, entries_block, 8);
  put(at + 80, 128, 4);
  put(at + 84, 128, 4);
}

static const uint64_t tables[] = {2, BLOCKS - 40};

static void put_gpt(int index, uint64_t first, uint64_t last) {
  for (int i = 0; i < 2; ++i) {
    uint64_t at = tables[i] * block_size + (uint64_t)index * 128;
    disk[at] = 1;
    put(at + 32, first, 8);
    put(at + 40, last, 8);
  }
}

static void seal_both(void) {
  seal(1, tables[0]);
  seal(BLOCKS - 1, tables[1]);
}

static void start_gpt(uint32_t size) {
  memset(disk, 0, sizeof(disk));
  block_size = size;
  put_mbr(0, 0xee, 1, BLOCKS - 1);
  put_header(1, tables[0]);
  put_header(BLOCKS - 1, tables[1]);
  put_gpt(0, 40, 99);
  put_gpt(4, 100, BLOCKS - 41);
  seal_both();
}

static void expect(size_t index, uint32_t number, uint64_t first,
                   uint64_t size) {
  uint32_t scale = block_size / 512;
  assert(index < count && entries[index].number == number);
  assert(entries[index].first == first * scale &&
         entries[index].count == size * scale);
}

static void expect_both(void) {
  assert(read_table() == TABLE_FOUND && count == 2 && skipped == 0);
  expect(0, 1, 40, 60);
  expect(1, 5, 100, BLOCKS - 140);
}

static void test_gpt(uint32_t size) {
  start_gpt(size);
  expect_both();
  // Either copy is enough.
  uint8_t* const headers[] = {disk + size, disk + (BLOCKS - 1) * (size_t)size};
  for (int i = 0; i < 2; ++i) {
    headers[i][60] ^= 1;  // Only the checksum shows this.
    expect_both();
    headers[i][60] ^= 1;
    disk[tables[i] * size + 57] ^= 1;
    expect_both();
    disk[tables[i] * size + 57] ^= 1;
  }
  failing = 1;
  expect_both();
  failing = UINT64_MAX;
  headers[0][60] ^= 1;
  headers[1][60] ^= 1;
  assert(read_table() == TABLE_DAMAGED && count == 0);

  // Entries which make no sense are left out.
  start_gpt(size);
  put_gpt(1, 39, 39);               // Within the table.
  put_gpt(2, 200, 199);             // Ends before it starts.
  put_gpt(3, BLOCKS - 41, BLOCKS);  // Beyond the end.
  put_gpt(5, 99, 100);              // Overlaps both.
  put_gpt(6, 0, UINT64_MAX);
  seal_both();
  assert(read_table() == TABLE_FOUND && count == 2 && skipped == 5);

  // More than fit.
  start_gpt(size);
  for (int i = 0; i < 12; ++i) {
    put_gpt(i, 100 + (uint64_t)i * 10, 109 + (uint64_t)i * 10);
  }
  seal_both();
  assert(read_table() == TABLE_FOUND && count == MAX && skipped == 4);
}

static void test_mbr(void) {
  memset(disk, 0, sizeof(disk));
  block_size = 512;
  assert(read_table() == TABLE_NONE);
  disk[510] = 0x55;
  disk[511] = 0xaa;
  assert(read_table() == TABLE_NONE);
  put_mbr(0, 0x83, 8, 92);
  put_mbr(1, 0x05, 100, 50);  // Extended.
  put_mbr(3, 0x83, 200, BLOCKS - 200);
  disk[446] = 0x80;
  assert(read_table() == TABLE_FOUND && count == 2 && skipped == 1);
  expect(0, 1, 8, 92);
  expect(1, 4, 200, BLOCKS - 200);
  failing = 0;
  assert(read_table() == TABLE_UNREADABLE);
  failing = UINT64_MAX;

  // Nothing of these can be an MBR.
  disk[446] = 0x12;
  assert(read_table() == TABLE_NONE && count == 0);
  disk[446] = 0;
  put_mbr(3, 0x83, 200, BLOCKS - 199);
  assert(read_table() == TABLE_NONE);
  put_mbr(3, 0x83, 50, 100);
  assert(read_table() == TABLE_NONE);
  put_mbr(3, 0x83, 0, 5);
  assert(read_table() == TABLE_NONE);
}

// Whatever is on the disk, partitions are on it and do not overlap.
static void check_entries(void) {
  uint64_t end = BLOCKS * (uint64_t)(block_size / 512);
  for (size_t i = 0; i < count; ++i) {
    const struct table_entry* a = &entries[i];
    assert(a->count != 0 && a->first != 0 && a->first < end &&
           a->count <= end - a->first);
    for (size_t j = 0; j < i; ++j) {
      const struct table_entry* b = &entries[j];
      assert(a->first >= b->first + b->count ||
             b->first >= a->first + a->count);
    }
  }
}

static void test_random(void) {
  srand(1);
  size_t found = 0;
  for (int round = 0; round < 40000; ++round) {
    if (round % 20 == 0) {
      start_gpt(512);
    }
    if (round % 4 == 0) {
      // Any MBR entry.
      disk[446 + (rand() % 64)] = (uint8_t)rand();
    } else {
      // Any field, with a correct checksum unless that was what changed.
      uint64_t at = rand() % 2 ? 512 + rand() % 92 : 1024 + rand() % 1024;
      disk[at] = (uint8_t)(rand() % 3 == 0 ? 0xff : rand());
      if (rand() % 8 != 0) {
        put(512 + 88, crc(disk + 1024, 128 * 128), 4);
        put(512 + 16, 0, 4);
        put(512 + 16, crc(disk + 512, 92), 4);
      }
    }
    found += read_table() == TABLE_FOUND;
    check_entries();
  }
  assert(found > 1000);
}

int main(void) {
  test_gpt(512);
  test_gpt(4096);
  test_mbr();
  test_random();
  assert(table_read(2, 512, entries, MAX, &count, &skipped) == TABLE_NONE);
  assert(table_read(BLOCKS, 8192, entries, MAX, &count, &skipped) ==
         TABLE_NONE);
  puts("Partition table tests passed.");
  return 0;
}
