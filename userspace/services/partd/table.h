#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reader for GPT and MBR partition tables. Nothing on the disk is trusted.

// Largest block size of a disk which can have a table.
#define TABLE_MAX_BLOCK_SIZE 4096

struct table_entry {
  uint32_t number;  // Its place in the table, starting at one.
  // In sectors of BLK_SECTOR_SIZE. Entries are on the disk and never overlap.
  uint64_t first;
  uint64_t count;
};

enum table_result {
  TABLE_FOUND,
  TABLE_NONE,
  TABLE_DAMAGED,  // There is a GPT, but neither of its copies can be used.
  TABLE_UNREADABLE,
};

// Read whole blocks from the disk, starting at one of them. Provided by the user of the
// table. Returns false if that fails.
bool table_read_disk(uint64_t block, void* out, size_t length);

// Find the partitions of a disk with this many blocks. Sets skipped to how many cannot
// be used, because they make no sense, are extended ones of an MBR, or do not fit.
enum table_result table_read(uint64_t block_count, uint32_t block_size,
                             struct table_entry* entries, size_t max_entries,
                             size_t* entry_count, size_t* skipped);
