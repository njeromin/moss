#include "filesystem.h"

#include <log.h>
#include <syscall.h>
#include <fsd/client.h>
#include <fsd/daemon.h>
#include <program/program.h>
#include "fs_test.h"

#define MAX_LISTED 32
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

static const char* type_suffix(uint32_t type) {
  switch (type) {
    case FSD_NODE_DIR:
      return "/";
    case FSD_NODE_SYMLINK:
      return " (link)";
    case FSD_NODE_OTHER:
      return " (special)";
    default:
      return "";
  }
}

static int list(uint32_t root) {
  uint64_t cookie = 0;
  for (unsigned listed = 0; listed < MAX_LISTED;) {
    struct fsd_dirent entries[FSD_MAX_DIRENTS_PER_RESP];
    size_t count;
    int err = fsd_client_readdir(root, &cookie, entries,
                                 FSD_MAX_DIRENTS_PER_RESP, &count);
    if (err != FSD_SUCCESS || count == 0) {
      return err;
    }
    for (size_t i = 0; i < count && listed < MAX_LISTED; ++i, ++listed) {
      log_line("initd: /%s%s", entries[i].name, type_suffix(entries[i].type));
    }
  }
  log_line("initd: only the first %u are shown", MAX_LISTED);
  return FSD_SUCCESS;
}

void filesystem_use(uint32_t disk, const struct cpio_file* ext2d) {
  uint32_t root;
  uint32_t root_end;
  int err = sys_channel_create(0, CAP_SLOT_ANY, CAP_SLOT_ANY, &root, &root_end);
  if (err == SYS_OK) {
    err = start(disk, root_end, ext2d);
    sys_cap_delete(root_end);
  }
  sys_cap_delete(disk);
  if (err != SYS_OK) {
    log_line("initd: cannot start ext2d (error -%u)", (unsigned)-err);
    return;
  }

  // This also waits until ext2d is ready, or has given up.
  struct fsd_attr attr;
  int status = fsd_client_stat(root, &attr);
  if (status == FSD_ERR_NO_CONNECTION) {
    fsd_client_close(root);  // ext2d has said why.
    return;
  }
  if (status == FSD_SUCCESS) {
    status = list(root);
  }
  if (status != FSD_SUCCESS) {
    log_line("initd: cannot list files (error -%u)", (unsigned)-status);
  }
  bool is_test;
  int failed_step = fs_test(root, &is_test);
  if (failed_step != 0) {
    log_line("initd: filesystem test failed at step %u", (unsigned)failed_step);
  } else if (is_test) {
    log_line("initd: filesystem test passed");
  }
  // Nothing else uses filesystems yet, so leave the channel open.
}
