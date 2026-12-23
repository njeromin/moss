#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A disk in memory for ext2d, in place of its cache and clock. It can go back to what
// was on it after any write, and be checked with e2fsck.

// In the past, as e2fsck complains about the future.
#define DATE (UINT64_C(1750000000) * 1000000000 + 123456789)

extern uint8_t* disk;
extern size_t disk_size;
extern uint64_t date;

// Every write since the log was cleared, with what was there before.
struct change {
  uint64_t offset;
  size_t length;
  uint8_t* before;
  uint8_t* after;
};
extern struct change* changes;
extern size_t change_count;
extern bool logging;
extern size_t writes_left;  // Until the disk fails.
extern size_t flushes;

void clear_log(void);

extern char image_path[4096];
extern size_t checks;  // How often e2fsck has run.

// Replace the disk with the image.
void load_image(void);

// Write the disk to the image and check that. Without must_be_clean, blocks may be
// marked as used which are not, and counts may be wrong.
void check_image(bool must_be_clean);

// Let e2fsck repair the disk by itself, as it does when a system starts. With
// allow_help, it may also ask questions, which are answered with yes. Returns whether
// it did.
bool repair_image(bool allow_help);
