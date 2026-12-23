#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syscall.h>
#include <fsd/daemon.h>
#include <fsd/server.h>
#include "cache.h"
#include "ext2.h"

static struct ext2 fs;
static struct fsd_server server;

// Nodes are inode numbers, so there is nothing to allocate or release. An inode
// is read again for each operation, usually from the cache.
static void* to_node(uint32_t number) {
  return (void*)(uintptr_t)number;
}

static int get_inode(void* node, struct ext2_inode* inode) {
  return ext2_get_inode(&fs, (uint32_t)(uintptr_t)node, inode);
}

static int lookup(void* context, void* parent, const char* name, void** out,
                  bool* is_dir) {
  (void)context;
  struct ext2_inode inode;
  uint32_t number;
  int err = get_inode(parent, &inode);
  if (err == FSD_SUCCESS) {
    err = ext2_lookup(&fs, &inode, name, &number);
  }
  if (err == FSD_SUCCESS) {
    err = ext2_get_inode(&fs, number, &inode);
  }
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (inode.type != FSD_NODE_FILE && inode.type != FSD_NODE_DIR) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  *out = to_node(number);
  *is_dir = inode.type == FSD_NODE_DIR;
  return FSD_SUCCESS;
}

static int read(void* context, void* node, uint64_t offset, void* buffer,
                size_t length, size_t* actual) {
  (void)context;
  struct ext2_inode inode;
  int err = get_inode(node, &inode);
  return err == FSD_SUCCESS
             ? ext2_read(&fs, &inode, offset, buffer, length, actual)
             : err;
}

static int getattr(void* context, void* node, struct fsd_attr* attr) {
  (void)context;
  struct ext2_inode inode;
  int err = get_inode(node, &inode);
  if (err == FSD_SUCCESS) {
    *attr = (struct fsd_attr){
        .inode = (uintptr_t)node,
        .size = inode.size,
        .type = inode.type,
        .permissions = inode.permissions,
    };
  }
  return err;
}

static int readdir(void* context, void* node, uint64_t* cookie,
                   struct fsd_dirent* entries, size_t max_entries,
                   size_t* count) {
  (void)context;
  struct ext2_inode inode;
  int err = get_inode(node, &inode);
  return err == FSD_SUCCESS
             ? ext2_list(&fs, &inode, cookie, entries, max_entries, count)
             : err;
}

static const struct fsd_ops operations = {
    .lookup = lookup,
    .read = read,
    .getattr = getattr,
    .readdir = readdir,
};

int main(void) {
  uint64_t disk_size;
  int err = cache_open(FSD_DAEMON_SLOT_DISK, &disk_size);
  if (err == FSD_SUCCESS) {
    err = ext2_mount(&fs, disk_size);
  }
  if (err == FSD_SUCCESS) {
    log_line("ext2d: mounted read-only, %u blocks of %u bytes%s",
             fs.block_count, fs.block_size,
             fs.clean ? "" : ", not unmounted properly");
    err = fsd_server_init(&server, &operations, NULL, FSD_DAEMON_SLOT_ROOT,
                          to_node(EXT2_ROOT_INODE));
    if (err == FSD_SUCCESS) {
      err = fsd_server_run(&server);
    }
  }
  if (err == FSD_ERR_NOT_FOUND) {
    log_line("ext2d: disk has no ext2 filesystem");
  } else if (err == FSD_ERR_NOT_SUPPORTED) {
    log_line("ext2d: filesystem uses unsupported features");
  } else if (err != FSD_SUCCESS) {
    log_line("ext2d: stopped (error -%u)", (unsigned)-err);
  }
  // Exiting does not close these, so tell the clients and the driver.
  sys_cap_delete(FSD_DAEMON_SLOT_ROOT);
  sys_cap_delete(FSD_DAEMON_SLOT_DISK);
  return err != FSD_SUCCESS;
}
