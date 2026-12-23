#pragma once

#include <stddef.h>
#include <stdint.h>

// Recently used parts of the disk, kept in memory. Functions return an
// fsd_status.

// Set up the cache for the disk behind a channel, and get its size in bytes.
int cache_open(uint32_t channel, uint64_t* disk_size);

// Copy from any position on the disk, which may not extend beyond its end.
int cache_read(uint64_t offset, void* out, size_t length);
