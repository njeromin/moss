#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <fsd/protocol.h>

// Read-only access to an ext2 filesystem, using cache.h. Nothing on the disk is
// trusted. Functions return an fsd_status, which is FSD_ERR_CORRUPT if the
// filesystem makes no sense.

#define EXT2_ROOT_INODE 2
#define EXT2_POINTER_COUNT 15

struct ext2 {
  uint32_t block_size;
  uint32_t first_block;
  uint32_t block_count;
  uint32_t inode_count;
  uint32_t inodes_per_group;
  uint32_t inode_size;
  bool has_types;  // Directory entries include the type.
  bool clean;      // It was unmounted properly.
};

struct ext2_inode {
  uint32_t type;  // enum fsd_node_type
  uint32_t permissions;
  uint64_t size;
  uint32_t pointers[EXT2_POINTER_COUNT];
};

// Returns FSD_ERR_NOT_FOUND if this is not ext2, and FSD_ERR_NOT_SUPPORTED if it
// uses features which are needed to read it, such as those of ext4.
int ext2_mount(struct ext2* fs, uint64_t disk_size);

int ext2_get_inode(const struct ext2* fs, uint32_t number,
                   struct ext2_inode* inode);

// Read from a file. Stops at its end.
int ext2_read(const struct ext2* fs, const struct ext2_inode* inode,
              uint64_t offset, void* out, size_t length, size_t* actual);

// Find a name in a directory.
int ext2_lookup(const struct ext2* fs, const struct ext2_inode* directory,
                const char* name, uint32_t* number);

// List a directory, leaving out "." and "..". The cookie starts as zero, and the
// count is zero at the end.
int ext2_list(const struct ext2* fs, const struct ext2_inode* directory,
              uint64_t* cookie, struct fsd_dirent* entries, size_t max_entries,
              size_t* count);
