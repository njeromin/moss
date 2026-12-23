#pragma once

#include <stdint.h>

// The page which tells programs the date. It is only written by whatever knows the
// date, and only read by the others. Both sides must access it atomically.
struct clock_page {
  // Zero until the date is known, then CLOCK_PAGE_VERSION. Set last. Fields may be
  // added at the end without changing the version.
  uint32_t version;
  uint32_t reserved;
  // Add this to the time from SYSCALL_CLOCK_GET, wrapping around, to get the
  // nanoseconds since 1970 in UTC. It can change at any time.
  uint64_t offset;
};

#define CLOCK_PAGE_VERSION 1

// Publish the offset.
static inline void clock_page_set(struct clock_page* page, uint64_t offset) {
  __atomic_store_n(&page->offset, offset, __ATOMIC_RELAXED);
  __atomic_store_n(&page->version, CLOCK_PAGE_VERSION, __ATOMIC_RELEASE);
}

// Get the offset, or zero if the date is not known, which counts from the start of
// the machine. The page may be NULL.
static inline uint64_t clock_page_offset(const struct clock_page* page) {
  if (page == 0 || __atomic_load_n(&page->version, __ATOMIC_ACQUIRE) !=
                       CLOCK_PAGE_VERSION) {
    return 0;
  }
  return __atomic_load_n(&page->offset, __ATOMIC_RELAXED);
}
