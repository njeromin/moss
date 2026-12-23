#include <services/filesystem.h>

#include <syscall.h>
#include <fsd/daemon.h>
#include <program/program.h>

// It uses about 400 KiB with one client.
#define EXT2D_MEMORY_RESERVED (1024 * 1024)
#define EXT2D_MEMORY_LIMIT (16 * 1024 * 1024)

static int start(uint32_t disk, uint32_t root, const struct cpio_file* ext2d) {
  struct program program;
  int err = program_load(ext2d->data, ext2d->size, EXT2D_MEMORY_RESERVED,
                         EXT2D_MEMORY_LIMIT, &program);
  if (err != SYS_OK) {
    return err;
  }
  err = program_grant(&program, disk, FSD_DAEMON_SLOT_DISK);
  if (err == SYS_OK) {
    err = program_grant(&program, root, FSD_DAEMON_SLOT_ROOT);
  }
  if (err != SYS_OK) {
    program_destroy(&program);
    return err;
  }
  return program_start(&program);
}

int filesystem_start(uint32_t disk, const struct cpio_file* ext2d,
                     uint32_t* root) {
  uint32_t root_end;
  int err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, root, &root_end);
  if (err == SYS_OK) {
    err = start(disk, root_end, ext2d);
    sys_cap_delete(root_end);
    if (err != SYS_OK) {
      sys_cap_delete(*root);
    }
  }
  sys_cap_delete(disk);
  return err;
}
