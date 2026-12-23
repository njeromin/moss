#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <fsd/protocol.h>

// Access to an ext2 filesystem, using fsd/cache.h. Nothing on the disk is
// trusted. Functions return an fsd_status, which is FSD_ERR_CORRUPT if the
// filesystem makes no sense.

#define EXT2_ROOT_INODE 2
#define EXT2_POINTER_COUNT 15

struct ext2 {
  uint32_t block_size;
  uint32_t first_block;
  uint32_t block_count;
  uint32_t inode_count;
  uint32_t blocks_per_group;
  uint32_t inodes_per_group;
  uint32_t group_count;
  uint32_t inode_size;
  uint32_t first_inode;  // Which is not reserved.
  bool has_types;  // Directory entries include the type.
  struct fsd_info info;
  bool clean;      // It was unmounted properly, and has no known errors.

  // The rest is for writing.
  bool writable;
  bool changed;  // Since the last ext2_sync.
  bool large_files;
  uint16_t state;
  uint32_t free_blocks;
  uint32_t free_inodes;
  uint32_t orphans;  // Inodes from ext2_unlink which are still to be freed.
};

struct ext2_inode {
  uint32_t type;  // enum fsd_node_type
  uint32_t permissions;
  uint32_t links;  // Zero once it has been removed from all directories.
  uint64_t size;
  int64_t modified;  // In nanoseconds since 1970.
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

// Writing, in write.c and names.c. Changes go straight to the disk, in an order which
// lets "e2fsck -p" finish or undo them if the next one is never made. After
// finding damage or failing to use the disk, fs->writable is cleared and all of
// these return FSD_ERR_READ_ONLY.

// Allow writing. Returns FSD_ERR_READ_ONLY if the filesystem has to be checked first,
// and FSD_ERR_NOT_SUPPORTED if it uses features which are needed to write to it.
int ext2_enable_writing(struct ext2* fs);

// Write to a file, extending it if necessary. This can write less than everything if
// the disk is full, but not nothing.
int ext2_write(struct ext2* fs, uint32_t number, uint64_t offset,
               const void* data, size_t length, size_t* actual);

// Change the size of a file. What is added to it is zero.
int ext2_truncate(struct ext2* fs, uint32_t number, uint64_t size);

// Make all changes survive a loss of power, and mark the filesystem as unmounted
// properly until the next change. Does nothing if there were no changes. It cannot be
// marked while there are orphans.
int ext2_sync(struct ext2* fs);

// Create an empty file or directory. The type is an enum fsd_node_type, and the name
// may not be "." or "..".
int ext2_create(struct ext2* fs, uint32_t directory, const char* name,
                uint32_t type, uint32_t* number);

// Remove a name from a directory. It must be that of a directory, which has to be
// empty, or of anything else, as given. If that was the last name, the inode is an
// orphan, which can still be used until it is given to ext2_free_inode.
int ext2_unlink(struct ext2* fs, uint32_t directory, const char* name,
                bool is_directory, uint32_t* number, bool* orphan);
int ext2_free_inode(struct ext2* fs, uint32_t number);

// Give something another name, which can be in another directory. This replaces what
// has that name, if it is an empty directory for a directory, or anything else
// otherwise. That may become an orphan, as for ext2_unlink. The new name exists at all
// times if it did before. If the machine stops while something is being replaced, or a
// directory moved, "e2fsck -p" can need help, but nothing is lost. A directory then
// has one of the two names.
int ext2_rename(struct ext2* fs, uint32_t from, const char* name, uint32_t to,
                const char* new_name, uint32_t* replaced, bool* orphan);
