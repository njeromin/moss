#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <syscall.h>
#include <fsd/cache.h>
#include <fsd/daemon.h>
#include <fsd/server.h>
#include "date.h"
#include "ext2.h"

// How long to wait after the last change before marking the disk as unmounted properly.
// The machine can be turned off without notice at any time.
#define IDLE_NS 1000000000ULL

static struct ext2 fs;
static uint64_t last_change;
static bool unsynced;  // Whether anything has changed since the last sync.
static struct fsd_server server;

// An inode which the server refers to. It is read again for each operation, usually
// from the cache. This only exists to know when a removed one is no longer used.
struct node {
  struct node* next;
  uint32_t number;
  uint32_t references;
  bool orphan;  // Free the inode at the end.
};

static struct node* nodes[256];

static struct node** find_node(uint32_t number) {
  struct node** at = &nodes[number % (sizeof(nodes) / sizeof(nodes[0]))];
  while (*at != NULL && (*at)->number != number) {
    at = &(*at)->next;
  }
  return at;
}

// Get another reference to an inode. Returns NULL if there is no memory.
static struct node* open_node(uint32_t number) {
  struct node** at = find_node(number);
  if (*at == NULL) {
    struct node* node = malloc(sizeof(*node));
    if (node == NULL) {
      return NULL;
    }
    *node = (struct node){.number = number};
    *at = node;
  }
  ++(*at)->references;
  return *at;
}

static uint32_t number_of(const void* node) {
  return ((const struct node*)node)->number;
}

static int get_inode(const void* node, struct ext2_inode* inode) {
  return ext2_get_inode(&fs, number_of(node), inode);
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
  *out = open_node(number);
  *is_dir = inode.type == FSD_NODE_DIR;
  return *out != NULL ? FSD_SUCCESS : FSD_ERR_NO_SPACE;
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
        .inode = number_of(node),
        .size = inode.size,
        .type = inode.type,
        .permissions = inode.permissions,
        .modified = inode.modified,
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

// Called after everything which may have changed the disk.
static int changed(int err) {
  sys_clock_get(&last_change);
  unsynced = true;
  if (!fs.writable && err != FSD_ERR_READ_ONLY) {
    log_line("ext2d: stopped writing (error -%u), check the disk",
             (unsigned)-err);
  }
  return err;
}

static int write(void* context, void* node, uint64_t offset, const void* data,
                 size_t length, size_t* actual) {
  (void)context;
  return changed(
      ext2_write(&fs, number_of(node), offset, data, length, actual));
}

static int truncate(void* context, void* node, uint64_t size) {
  (void)context;
  return changed(ext2_truncate(&fs, number_of(node), size));
}

static int create(void* context, void* parent, const char* name, uint32_t type,
                  void** out) {
  (void)context;
  uint32_t number;
  int err = changed(ext2_create(&fs, number_of(parent), name, type, &number));
  if (err != FSD_SUCCESS) {
    return err;
  }
  *out = open_node(number);
  return *out != NULL ? FSD_SUCCESS : FSD_ERR_NO_SPACE;
}

// Free an inode without any names, now or once nobody uses it any more.
static int free_unused(uint32_t number) {
  struct node* node = *find_node(number);
  if (node != NULL) {
    node->orphan = true;
    return FSD_SUCCESS;
  }
  return changed(ext2_free_inode(&fs, number));
}

static int unlink(void* context, void* parent, const char* name, bool is_dir) {
  (void)context;
  uint32_t number;
  bool orphan;
  int err = changed(
      ext2_unlink(&fs, number_of(parent), name, is_dir, &number, &orphan));
  return err == FSD_SUCCESS && orphan ? free_unused(number) : err;
}

static int rename(void* context, void* from, const char* name, void* to,
                  const char* new_name) {
  (void)context;
  uint32_t number;
  bool orphan;
  int err = changed(ext2_rename(&fs, number_of(from), name, number_of(to),
                                new_name, &number, &orphan));
  return err == FSD_SUCCESS && orphan ? free_unused(number) : err;
}

static int sync(void* context) {
  (void)context;
  int err = changed(ext2_sync(&fs));
  unsynced = false;
  return err;
}

static int info(void* context, struct fsd_info* out) {
  (void)context;
  *out = fs.info;
  return FSD_SUCCESS;
}

static void retain(void* context, void* node) {
  (void)context;
  ++((struct node*)node)->references;
}

static void release(void* context, void* pointer) {
  (void)context;
  struct node* node = pointer;
  if (--node->references != 0) {
    return;
  }
  *find_node(node->number) = node->next;
  if (node->orphan) {
    changed(ext2_free_inode(&fs, node->number));
  }
  free(node);
}

static const struct fsd_ops read_only_operations = {
    .lookup = lookup,
    .read = read,
    .getattr = getattr,
    .readdir = readdir,
    .retain_node = retain,
    .release_node = release,
    .info = info,
};

static const struct fsd_ops operations = {
    .lookup = lookup,
    .create = create,
    .read = read,
    .write = write,
    .getattr = getattr,
    .readdir = readdir,
    .unlink = unlink,
    .rename = rename,
    .truncate = truncate,
    .sync = sync,
    .retain_node = retain,
    .release_node = release,
    .info = info,
};

// Serve clients until all have gone.
static int run(void) {
  int err = FSD_SUCCESS;
  while (err == FSD_SUCCESS && server.active_connections != 0) {
    err = fsd_server_step(&server, unsynced ? IDLE_NS : TIMEOUT_FOREVER);
    uint64_t now;
    if (unsynced && sys_clock_get(&now) == SYS_OK &&
        now - last_change >= IDLE_NS) {
      changed(ext2_sync(&fs));
      unsynced = false;
    }
  }
  int sync_err = ext2_sync(&fs);
  return err == FSD_SUCCESS ? sync_err : err;
}

static const char* enable_writing(bool read_only_disk) {
  if (read_only_disk) {
    return "read-only";
  }
  switch (ext2_enable_writing(&fs)) {
    case FSD_SUCCESS:
      return "writable";
    case FSD_ERR_READ_ONLY:
      return "read-only until it is checked with e2fsck";
    default:
      return "read-only, as it cannot be written to";
  }
}

int main(void) {
  date_open();
  uint64_t disk_size;
  bool read_only;
  int err = cache_open(FSD_DAEMON_SLOT_DISK, &disk_size, &read_only);
  if (err == FSD_SUCCESS) {
    err = ext2_mount(&fs, disk_size);
  }
  if (err == FSD_SUCCESS) {
    const char* mode = enable_writing(read_only);
    log_line("ext2d: mounted %u blocks of %u bytes, %s", fs.block_count,
             fs.block_size, mode);
    struct node* root = open_node(EXT2_ROOT_INODE);
    err = root == NULL
              ? FSD_ERR_NO_SPACE
              : fsd_server_init(
                    &server, fs.writable ? &operations : &read_only_operations,
                    NULL, FSD_DAEMON_SLOT_ROOT, root);
    if (err == FSD_SUCCESS) {
      err = run();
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
