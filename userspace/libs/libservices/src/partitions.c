#include <services/partitions.h>

#include <syscall.h>
#include <program/program.h>

#define PARTD_MEMORY_RESERVED (512 * 1024)
#define PARTD_MEMORY_LIMIT (4 * 1024 * 1024)

// Takes over both channels, even if it fails.
static int start(uint32_t disk, uint32_t announcements,
                 const struct cpio_file* partd) {
  struct program program;
  int err = program_load(partd->data, partd->size, PARTD_MEMORY_RESERVED,
                         PARTD_MEMORY_LIMIT, &program);
  if (err != SYS_OK) {
    sys_cap_delete(disk);
    sys_cap_delete(announcements);
    return err;
  }
  int disk_err = program_give(&program, disk, PARTD_SLOT_DISK);
  // Only partd has it, so its closing shows when partd has finished.
  err = program_give(&program, announcements, PARTD_SLOT_PARTITIONS);
  err = disk_err != SYS_OK ? disk_err : err;
  if (err != SYS_OK) {
    program_destroy(&program);
    return err;
  }
  return program_start(&program);
}

int partitions_start(uint32_t disk, const struct cpio_file* partd,
                     uint32_t* partitions) {
  uint32_t partd_end;
  int err =
      sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, partitions, &partd_end);
  if (err != SYS_OK) {
    sys_cap_delete(disk);
    return err;
  }
  err = start(disk, partd_end, partd);
  if (err != SYS_OK) {
    sys_cap_delete(*partitions);
  }
  return err;
}

bool partitions_next(uint32_t partitions, struct blk_partition* partition,
                     uint32_t* channel) {
  sys_object_wait_one(partitions, SIGNAL_READABLE | SIGNAL_PEER_CLOSED,
                      TIMEOUT_FOREVER, NULL);
  size_t size;
  size_t cap_count;
  if (sys_channel_read(partitions, partition, sizeof(*partition), &size,
                       channel, 1, &cap_count) == SYS_OK &&
      size == sizeof(*partition) && cap_count == 1) {
    return true;
  }
  sys_cap_delete(partitions);
  return false;
}
