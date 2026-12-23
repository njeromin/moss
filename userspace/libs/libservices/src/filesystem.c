#include <services/filesystem.h>

#include <syscall.h>
#include <fsd/daemon.h>
#include <program/program.h>

// It uses about 400 KiB with one client.
#define EXT2D_MEMORY_RESERVED (1024 * 1024)
#define EXT2D_MEMORY_LIMIT (16 * 1024 * 1024)

// Takes over both channels, even if it fails.
static int start(uint32_t disk, uint32_t root, uint32_t clock,
                 const struct cpio_file* ext2d) {
  struct program program;
  int err = program_load(ext2d->data, ext2d->size, EXT2D_MEMORY_RESERVED,
                         EXT2D_MEMORY_LIMIT, &program);
  if (err != SYS_OK) {
    sys_cap_delete(disk);
    sys_cap_delete(root);
    return err;
  }
  int disk_err = program_give(&program, disk, FSD_DAEMON_SLOT_DISK);
  int root_err = program_give(&program, root, FSD_DAEMON_SLOT_ROOT);
  err = disk_err != SYS_OK ? disk_err : root_err;
  if (err == SYS_OK && clock != CAP_SLOT_NULL) {
    err = sys_cap_copy(clock, program.cnode, FSD_DAEMON_SLOT_CLOCK,
                       CAP_RIGHT_READ, NULL);
  }
  if (err != SYS_OK) {
    program_destroy(&program);
    return err;
  }
  return program_start(&program);
}

int filesystem_start(uint32_t disk, uint32_t clock,
                     const struct cpio_file* ext2d, uint32_t* root) {
  uint32_t root_end;
  int err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, root, &root_end);
  if (err != SYS_OK) {
    sys_cap_delete(disk);
    return err;
  }
  err = start(disk, root_end, clock, ext2d);
  if (err != SYS_OK) {
    sys_cap_delete(*root);
  }
  return err;
}
