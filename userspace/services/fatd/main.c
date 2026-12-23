#include <log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <syscall.h>
#include <fsd/cache.h>
#include <fsd/daemon.h>
#include <fsd/server.h>
#include "fat.h"

static struct fat fat;
static struct fsd_server server;

// What a client has open. Nothing on the disk changes, so there can be several for the
// same file.
struct node {
  struct fat_file file;
  uint32_t references;
};

bool read_disk(uint64_t offset, void* buffer, size_t length) {
  // This also refuses to go beyond the end of the disk.
  return cache_read(offset, buffer, length) == FSD_SUCCESS;
}

// Make a node with one reference. Returns NULL if there is no memory.
static struct node* open_node(const struct fat_file* file) {
  struct node* node = malloc(sizeof(*node));
  if (node != NULL) {
    *node = (struct node){.file = *file, .references = 1};
  }
  return node;
}

static const struct fat_file* file_of(const void* node) {
  return &((const struct node*)node)->file;
}

// FAT has no inodes, but clients use their numbers to tell files apart.
static uint64_t inode_of(const struct fat_file* file) {
  return file->entry_offset != 0 ? file->entry_offset : 1;
}

static uint32_t type_of(const struct fat_file* file) {
  return file->is_dir ? FSD_NODE_DIR : FSD_NODE_FILE;
}

static int status_of(enum fat_result result) {
  switch (result) {
    case FAT_FOUND:
      return FSD_SUCCESS;
    case FAT_NONE:
      return FSD_ERR_NOT_FOUND;
    default:
      return FSD_ERR_IO;
  }
}

static int lookup(void* context, void* parent, const char* name, void** out,
                  bool* is_dir) {
  (void)context;
  const struct fat_file* directory = file_of(parent);
  if (!directory->is_dir) {
    return FSD_ERR_NOT_DIR;
  }
  struct fat_file file;
  int err = status_of(fat_lookup(&fat, directory, name, &file));
  if (err != FSD_SUCCESS) {
    return err;
  }
  *out = open_node(&file);
  *is_dir = file.is_dir;
  return *out != NULL ? FSD_SUCCESS : FSD_ERR_NO_SPACE;
}

static int read(void* context, void* node, uint64_t offset, void* buffer,
                size_t length, size_t* actual) {
  (void)context;
  const struct fat_file* file = file_of(node);
  if (file->is_dir) {
    return FSD_ERR_IS_DIR;
  }
  return fat_read(&fat, file, offset, buffer, length, actual) ? FSD_SUCCESS
                                                              : FSD_ERR_IO;
}

static int getattr(void* context, void* node, struct fsd_attr* attr) {
  (void)context;
  const struct fat_file* file = file_of(node);
  *attr = (struct fsd_attr){
      .inode = inode_of(file),
      .size = file->size,
      .type = type_of(file),
      .permissions = 0555,  // FAT has none, so allow everything but writing.
  };
  return FSD_SUCCESS;
}

static int readdir(void* context, void* node, uint64_t* cookie,
                   struct fsd_dirent* entries, size_t max_entries,
                   size_t* count) {
  (void)context;
  const struct fat_file* directory = file_of(node);
  *count = 0;
  if (!directory->is_dir) {
    return FSD_ERR_NOT_DIR;
  }
  while (*count < max_entries) {
    struct fat_dirent entry;
    enum fat_result result = fat_readdir(&fat, directory, cookie, &entry);
    if (result == FAT_NONE) {
      break;
    }
    if (result != FAT_FOUND) {
      return FSD_ERR_IO;
    }
    struct fsd_dirent* out = &entries[*count];
    *out = (struct fsd_dirent){
        .inode = inode_of(&entry.file),
        .type = type_of(&entry.file),
        .name_len = (uint32_t)strlen(entry.name),
    };
    memcpy(out->name, entry.name, out->name_len);
    ++*count;
  }
  return FSD_SUCCESS;
}

static void retain(void* context, void* node) {
  (void)context;
  ++((struct node*)node)->references;
}

static void release(void* context, void* pointer) {
  (void)context;
  struct node* node = pointer;
  if (--node->references == 0) {
    free(node);
  }
}

_Static_assert(FAT_MAX_LABEL <= FSD_MAX_LABEL_LEN, "every label fits");

static int info(void* context, struct fsd_info* out) {
  (void)context;
  // FAT only has a serial number, which is too short for a UUID.
  *out = (struct fsd_info){0};
  return fat_label(&fat, out->label) == FAT_FAILED ? FSD_ERR_IO : FSD_SUCCESS;
}

// Without write, clients are told that this is read-only.
static const struct fsd_ops operations = {
    .lookup = lookup,
    .read = read,
    .getattr = getattr,
    .readdir = readdir,
    .retain_node = retain,
    .release_node = release,
    .info = info,
};

// Serve clients until all have gone. Returns an fsd_status.
static int run(void) {
  uint64_t disk_size;
  bool read_only;
  int err = cache_open(FSD_DAEMON_SLOT_DISK, &disk_size, &read_only);
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (!fat_open(&fat)) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  log_line("fatd: mounted %u clusters of %u bytes, read-only",
           fat.cluster_count, fat.sectors_per_cluster * fat.bytes_per_sector);

  const struct fat_file root_file = {
      .first_cluster = fat.root_cluster,
      .is_dir = true,
  };
  struct node* root = open_node(&root_file);
  if (root == NULL) {
    return FSD_ERR_NO_SPACE;
  }
  err = fsd_server_init(&server, &operations, NULL, FSD_DAEMON_SLOT_ROOT, root);
  return err == FSD_SUCCESS ? fsd_server_run(&server) : err;
}

int main(void) {
  int err = run();
  if (err == FSD_ERR_NOT_SUPPORTED) {
    log_line("fatd: disk has no FAT32 filesystem which can be used");
  } else if (err != FSD_SUCCESS) {
    log_line("fatd: stopped (error -%u)", (unsigned)-err);
  }
  // Exiting does not close these, so tell the clients and the driver.
  sys_cap_delete(FSD_DAEMON_SLOT_ROOT);
  sys_cap_delete(FSD_DAEMON_SLOT_DISK);
  return err != FSD_SUCCESS;
}
