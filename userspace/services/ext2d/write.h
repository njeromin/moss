#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "ext2.h"
#include "layout.h"

// What names.c uses of write.c. Functions return an fsd_status.

// Every change of the disk starts with the first, and passes its result through the
// second at the end.
int change_begin(struct ext2* fs);
int change_finish(struct ext2* fs, int err);

// A file or directory which is being changed.
struct file {
  uint64_t position;  // Of the inode on the disk.
  struct disk_inode inode;
  bool changed;  // The inode, since it was last stored.
};

// Fails with FSD_ERR_ACCESS_DENIED if it is marked as not to be changed.
int file_load(const struct ext2* fs, uint32_t number, struct file* file);

// Write the inode to the disk, with the current time unless told not to.
int file_store(const struct ext2* fs, struct file* file);
int file_store_same_time(const struct ext2* fs, struct file* file);

uint64_t file_size(const struct file* file);
void file_set_size(struct file* file, uint64_t size);

// Add a block to the end of something whose size is a multiple of the block size.
int file_append_block(struct ext2* fs, struct file* file, const void* contents);

// Free everything after a new size, and store the inode with that size. What is left
// to store after that is the number of sectors.
int file_shrink(struct ext2* fs, struct file* file, uint64_t size);
