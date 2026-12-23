#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reader for FAT32. Nothing on the disk is trusted.

// These include the terminating null byte.
#define FAT_MAX_NAME 256
#define FAT_MAX_LABEL 34

struct fat {
  uint32_t bytes_per_sector;
  uint32_t sectors_per_cluster;
  uint64_t fat_start;      // In bytes.
  uint64_t data_start;     // In bytes, where cluster 2 is.
  uint32_t cluster_count;  // They are numbered from 2.
  uint32_t root_cluster;
};

// A file or directory, and where its contents are.
struct fat_file {
  uint32_t first_cluster;
  uint32_t size;  // Zero for directories.
  bool is_dir;
  // Where its directory entry is on the disk, in bytes. No other file has the same. Zero
  // for the root, which has none.
  uint64_t entry_offset;
};

// What a directory has under one name.
struct fat_dirent {
  char name[FAT_MAX_NAME];
  struct fat_file file;
};

// Read from the disk, at a position in bytes. Provided by whoever uses this. Returns
// false if it fails.
bool read_disk(uint64_t offset, void* buffer, size_t length);

// Returns false if the disk cannot be read or has no FAT32 filesystem.
bool fat_open(struct fat* fat);

// Read part of a file. Sets actual to how much was read, which is less than length at
// the end of the file. Returns false if the disk cannot be read or is damaged.
bool fat_read(const struct fat* fat, const struct fat_file* file,
              uint64_t offset, void* buffer, size_t length, size_t* actual);

enum fat_result {
  FAT_FOUND,
  FAT_NONE,    // There is no such name, or no further entry.
  FAT_FAILED,  // The disk cannot be read or is damaged.
};

// Get the next entry of a directory, leaving out "." and "..". The position starts at
// zero and is moved on. Any other value is safe, but may give a short name.
enum fat_result fat_readdir(const struct fat* fat,
                            const struct fat_file* directory,
                            uint64_t* position, struct fat_dirent* entry);

// Get the label of the filesystem.
enum fat_result fat_label(const struct fat* fat, char label[FAT_MAX_LABEL]);

// Find a name in a directory, ignoring the case of ASCII letters.
enum fat_result fat_lookup(const struct fat* fat,
                           const struct fat_file* directory, const char* name,
                           struct fat_file* found);
