#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ext2.h"

// The structures on the disk, for ext2.c and write.c.

// They are little-endian.
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "big-endian machines need conversions");

#define SUPERBLOCK_OFFSET 1024
#define MIN_INODE_SIZE 128
#define MAX_BLOCK_SIZE 4096
#define DIRECT_COUNT 12
#define MAX_LEVELS 3

#define STATE_CLEAN 0x1
#define STATE_ERRORS 0x2
// Features which only matter for writing.
#define FEATURE_SPARSE_SUPER 0x1
#define FEATURE_LARGE_FILE 0x2

// Only the part which is used.
struct superblock {
  uint32_t inode_count;
  uint32_t block_count;
  uint32_t reserved_blocks;
  uint32_t free_blocks;
  uint32_t free_inodes;
  uint32_t first_block;
  uint32_t log_block_size;
  uint32_t unused2;
  uint32_t blocks_per_group;
  uint32_t unused3;
  uint32_t inodes_per_group;
  uint32_t mount_time;
  uint32_t write_time;
  uint32_t mount_counts;
  uint16_t magic;
  uint16_t state;
  uint32_t unused5[4];
  uint32_t revision;
  uint32_t unused6;
  uint32_t first_inode;  // Those before it are reserved.
  uint16_t inode_size;
  uint16_t unused7;
  uint32_t features_compat;
  uint32_t features_incompat;
  uint32_t features_read_only;
  uint8_t uuid[16];
  char label[16];  // Only ends with a null byte if it is shorter.
};

_Static_assert(offsetof(struct superblock, write_time) == 48 &&
                   offsetof(struct superblock, magic) == 56 &&
                   offsetof(struct superblock, features_read_only) == 100 &&
                   offsetof(struct superblock, label) == 120,
               "matches the disk");

struct group {
  uint32_t block_bitmap;
  uint32_t inode_bitmap;
  uint32_t inode_table;
  uint16_t free_blocks;
  uint16_t free_inodes;
  uint16_t directories;
  uint16_t unused1;
  uint32_t unused2[3];
};

_Static_assert(sizeof(struct group) == 32, "matches the disk");

#define MODE_DIRECTORY 0x4000
#define MODE_FILE 0x8000
#define MODE_SYMLINK 0xa000
#define MODE_TYPE 0xf000

#define INODE_IMMUTABLE 0x10
#define INODE_APPEND_ONLY 0x20
#define INODE_INDEXED 0x1000

struct disk_inode {
  uint16_t mode;
  uint16_t uid;
  uint32_t size;
  uint32_t access_time;
  uint32_t change_time;
  uint32_t modify_time;
  uint32_t delete_time;
  uint16_t gid;
  uint16_t links;
  uint32_t sectors;  // Of 512 bytes, with those for pointers.
  uint32_t flags;
  uint32_t unused1;
  uint32_t pointers[EXT2_POINTER_COUNT];
  uint32_t unused2;
  uint32_t attributes;  // Block with extended attributes.
  uint32_t size_high;  // For files. Directories use it for something else.
  uint32_t unused3[2];
  uint32_t owner_high;  // Upper halves of the uid and gid.
  uint32_t unused5;
  // Inodes of MIN_INODE_SIZE end here. Others say how much of the rest they have.
  uint16_t extra_size;
  uint16_t unused4;
  // Two more bits for the seconds, below the nanoseconds.
  uint32_t change_time_extra;
  uint32_t modify_time_extra;
};

_Static_assert(offsetof(struct disk_inode, sectors) == 28 &&
                   offsetof(struct disk_inode, pointers) == 40 &&
                   offsetof(struct disk_inode, size_high) == 108 &&
                   offsetof(struct disk_inode, extra_size) == MIN_INODE_SIZE &&
                   sizeof(struct disk_inode) == 140,
               "matches the disk");

struct entry_header {
  uint32_t inode;  // Zero if unused.
  uint16_t length;
  uint8_t name_length;
  uint8_t type;  // Zero if the filesystem does not have it.
};

_Static_assert(sizeof(struct entry_header) == 8, "matches the disk");

#define ENTRY_FILE 1
#define ENTRY_DIRECTORY 2
#define ENTRY_SYMLINK 7

struct entry {
  struct entry_header header;
  const char* name;  // Not null-terminated.
};

// Where to find the pointer to a block of a file. The first index is into the
// pointers in the inode, and there is one more for each level of the tree below it.
struct block_path {
  uint32_t levels;
  uint32_t index[1 + MAX_LEVELS];
};

// Blocks before the first one and after the last one are never valid.
static inline bool block_valid(const struct ext2* fs, uint64_t block) {
  return block >= fs->first_block && block < fs->block_count;
}

// These return an fsd_status.

int ext2_find_path(const struct ext2* fs, uint64_t block_index,
                   struct block_path* path);

int ext2_read_group(const struct ext2* fs, uint32_t number,
                    struct group* group);

int ext2_find_inode(const struct ext2* fs, uint32_t number, uint64_t* position);

// Read an inode which is in use, and find its position on the disk. The part after
// MIN_INODE_SIZE is zero if the filesystem does not have it.
int ext2_read_inode(const struct ext2* fs, uint32_t number,
                    struct disk_inode* inode, uint64_t* position);

// Load a block of a directory to look at its entries, and get where it is on the disk.
int ext2_load_entries(const struct ext2* fs, const struct ext2_inode* directory,
                      uint64_t index, uint32_t* block);

// Get the entry at an offset in the loaded block. Entries never cross blocks.
int ext2_get_entry(const struct ext2* fs, uint32_t offset, struct entry* entry);

// Whether an entry is "." or "..".
bool ext2_is_dot(const struct entry* entry);
