#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Recently used parts of the disk, kept in memory. Functions return an
// fsd_status. Positions may not extend beyond the end of the disk.

// Set up the cache for the disk behind a channel, and get its size in bytes.
int cache_open(uint32_t channel, uint64_t* disk_size, bool* read_only);

int cache_read(uint64_t offset, void* out, size_t length);

// Write to the disk, which has the data once this returns. It can still lose it if
// the power fails before the next flush.
int cache_write(uint64_t offset, const void* data, size_t length);

int cache_flush(void);
