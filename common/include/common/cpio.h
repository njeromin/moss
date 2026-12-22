#pragma once

#include <stddef.h>
#include <stdint.h>

// Reader for CPIO archives in the "newc" format, as used for the initramfs.

struct cpio_file {
  const char* name;
  const void* data;
  size_t size;
};

// Read the entry at *offset, which starts at zero, and advance past it. Returns
// 1 for a file, 0 at the end of the archive and -1 if it is malformed.
int cpio_next(const void* archive, size_t archive_size, size_t* offset,
              struct cpio_file* file);

// Find a file by its exact name. Returns 0 on success and -1 otherwise.
int cpio_find(const void* archive, size_t archive_size, const char* name,
              struct cpio_file* file);
