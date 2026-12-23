#pragma once

#include <stdbool.h>
#include <stdint.h>

// A virtio block device with one request queue.

#define DISK_MAX_REQUESTS 16

enum disk_operation {
  DISK_READ = 0,
  DISK_WRITE = 1,
  DISK_FLUSH = 4,
};

struct disk_completion {
  unsigned request;
  bool ok;
};

// Start the device given to this driver. Returns a syscall error code, with
// SYS_ERR_UNSUPPORTED if it is too old or would bypass the IOMMU.
int disk_open(void);
// Stop the device, so that it does not access memory any more.
void disk_close(void);

// The size in 512-byte sectors, which only includes whole blocks.
uint64_t disk_sectors(void);
// Requests must be aligned to this many bytes.
uint32_t disk_block_size(void);
// Largest request in bytes, a multiple of the block size.
uint32_t disk_max_transfer(void);
bool disk_read_only(void);
// Whether finished writes need a flush to be safe. If not, there must be none.
bool disk_caches_writes(void);

// Whether there is room for another request.
bool disk_ready(void);
// Start a request and return its number, which is below DISK_MAX_REQUESTS and
// not in use by another. address is that of the data as seen by the device; a
// flush has none. The caller checks that the request is
// aligned, that it is not too large, that the sectors exist
// and that the device has not broken down.
unsigned disk_start(enum disk_operation operation, uint64_t sector,
                    uint64_t address, uint32_t length);
// Get a request which has finished. Returns false if there is none.
bool disk_finish(struct disk_completion* out);
unsigned disk_in_flight(void);

// Handle an interrupt, before looking for finished requests. If the device has
// broken down it is stopped, and all of its requests finish with an error.
void disk_interrupt(void);
// Whether the device has broken down.
bool disk_failed(void);
