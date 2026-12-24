/* Host test of the namespace files. Run from the repository root:
 cc -std=gnu11 -Wall -Wextra -Iuserspace/libs/libnamespace/include -Iuserspace/libs/libfsd/include -Icommon/include \
 tests/namespace/files_test.c userspace/libs/libnamespace/src/*.c -o /tmp/files_test \
 && /tmp/files_test
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <common/syscall.h>
#include <fsd/client.h>
#include <namespace/files.h>

// Channels 1 and 2 are filesystems. Opening a path gives a channel from 10 on.
static char last[FSD_MAX_PATH_LEN];
static char last_new[FSD_MAX_PATH_LEN];
static uint32_t last_channel;
static int open_count;
static int synced;

static const char* const root_names[] = {"bin", "mnt", "docs"};

int fsd_client_open(uint32_t channel, const char* path, uint32_t flags,
                    uint32_t* out, struct fsd_attr* attr) {
  (void)flags;
  last_channel = channel;
  strcpy(last, path);
  if (strstr(path, "missing") != NULL ||
      (channel == 1 && strncmp(path, "/mnt", 4) == 0)) {
    return FSD_ERR_NOT_FOUND;
  }
  if (attr != NULL) {
    *attr = (struct fsd_attr){.inode = 5, .type = FSD_NODE_DIR};
  }
  ++open_count;
  *out = 10;
  return FSD_SUCCESS;
}

int fsd_client_readdir(uint32_t channel, uint64_t* cookie,
                       struct fsd_dirent* dirents, size_t max, size_t* count) {
  assert(channel == 10);
  *count = 0;
  for (; *count < max && *cookie < 3; ++*cookie) {
    struct fsd_dirent* dirent = &dirents[(*count)++];
    memset(dirent, 0, sizeof(*dirent));
    strcpy(dirent->name, root_names[*cookie]);
    dirent->inode = 20 + *cookie;
  }
  return FSD_SUCCESS;
}

int fsd_client_create(uint32_t channel, const char* name, uint32_t type,
                      uint32_t* out, struct fsd_attr* attr) {
  (void)type, (void)out, (void)attr;
  assert(channel == 10);
  strcpy(last_new, name);
  return FSD_SUCCESS;
}

int fsd_client_unlink(uint32_t channel, const char* name, uint32_t type) {
  return fsd_client_create(channel, name, type, NULL, NULL);
}

int fsd_client_rename(uint32_t channel, const char* path, const char* new_path) {
  last_channel = channel;
  strcpy(last, path);
  strcpy(last_new, new_path);
  return FSD_SUCCESS;
}

int fsd_client_sync(uint32_t channel) {
  synced += (int)channel;
  return channel == 1 ? FSD_ERR_IO : FSD_SUCCESS;
}

void fsd_client_close(uint32_t channel) {
  assert(channel == 10);
  --open_count;
}

static const struct namespace_entry entries[] = {
    {"/", 1}, {"/mnt/disk1", 2}, {"/mnt/disk2", 2}};
static const struct namespace_table names = {entries, 3};
static const struct namespace_table empty = {NULL, 0};

// Lists a directory with this many entries at a time, separated by spaces.
static const char* list(const char* path, size_t max) {
  static char text[200];
  uint32_t channel;
  uint64_t cookie = 0;
  text[0] = '\0';
  assert(namespace_open(&names, path, FSD_OPEN_DIRECTORY, &channel, NULL) == 0);
  for (;;) {
    struct fsd_dirent dirents[4];
    size_t count;
    assert(namespace_readdir(&names, path, channel, &cookie, dirents, max,
                             &count) == 0);
    if (count == 0) {
      break;
    }
    assert(count <= max);
    for (size_t i = 0; i < count; ++i) {
      assert(dirents[i].inode != 0);
      strcat(strcat(text, dirents[i].name), " ");
    }
  }
  if (channel != CAP_SLOT_NULL) {
    fsd_client_close(channel);
  }
  return text;
}

int main(void) {
  uint32_t channel;
  struct fsd_attr attr;

  // Each path goes to its own filesystem.
  assert(namespace_open(&names, "/docs/a", 0, &channel, &attr) == 0);
  assert(last_channel == 1 && strcmp(last, "/docs/a") == 0);
  fsd_client_close(channel);
  assert(namespace_open(&names, "/mnt/disk1/a", 0, &channel, NULL) == 0);
  assert(last_channel == 2 && strcmp(last, "/a") == 0);
  fsd_client_close(channel);
  assert(namespace_open(&names, "/mnt/disk3", 0, &channel, NULL) ==
         FSD_ERR_NOT_FOUND);
  assert(last_channel == 1);
  assert(namespace_open(&empty, "/", 0, &channel, NULL) == FSD_ERR_NOT_FOUND);

  // No filesystem has /mnt.
  assert(namespace_open(&names, "/mnt", 0, &channel, &attr) == 0);
  assert(channel == CAP_SLOT_NULL && attr.type == FSD_NODE_DIR);
  assert(namespace_open(&names, "/mnt", FSD_OPEN_WRITE, &channel, NULL) ==
         FSD_ERR_IS_DIR);

  // Added names are listed once, and replace those of the filesystem.
  for (size_t max = 1; max <= 4; ++max) {
    assert(strcmp(list("/", max), "bin docs mnt ") == 0);
    assert(strcmp(list("/mnt", max), "disk1 disk2 ") == 0);
    assert(strcmp(list("/mnt/disk1", max), "bin mnt docs ") == 0);
  }

  // What the namespace needs stays.
  const char* const fixed[] = {"/", "/mnt", "/mnt/disk1"};
  for (size_t i = 0; i < 3; ++i) {
    assert(namespace_is_fixed(&names, fixed[i]));
    assert(namespace_create(&names, fixed[i], FSD_NODE_DIR, NULL, NULL) ==
           FSD_ERR_ALREADY_EXISTS);
    assert(namespace_unlink(&names, fixed[i], FSD_NODE_DIR) == FSD_ERR_BUSY);
    assert(namespace_rename(&names, fixed[i], "/new") == FSD_ERR_BUSY);
    assert(namespace_rename(&names, "/new", fixed[i]) == FSD_ERR_BUSY);
  }
  assert(!namespace_is_fixed(&names, "/mn"));
  assert(!namespace_is_fixed(&names, "/mnt/disk"));

  assert(namespace_create(&names, "/new", FSD_NODE_DIR, NULL, NULL) == 0);
  assert(last_channel == 1 && strcmp(last, "/") == 0);
  assert(strcmp(last_new, "new") == 0);
  assert(namespace_unlink(&names, "/mnt/disk1/a/b", FSD_NODE_FILE) == 0);
  assert(last_channel == 2 && strcmp(last, "/a") == 0);
  assert(strcmp(last_new, "b") == 0);
  assert(namespace_create(&names, "/mnt/new", FSD_NODE_DIR, NULL, NULL) ==
         FSD_ERR_ACCESS_DENIED);
  assert(namespace_unlink(&names, "/mnt/new", FSD_NODE_DIR) ==
         FSD_ERR_NOT_FOUND);

  assert(namespace_rename(&names, "/mnt/disk1/a", "/mnt/disk1/b") == 0);
  assert(last_channel == 2 && strcmp(last, "/a") == 0);
  assert(strcmp(last_new, "/b") == 0);
  assert(namespace_rename(&names, "/a", "/mnt/disk1/a") ==
         FSD_ERR_OTHER_FILESYSTEM);

  // All are synced, even after an error.
  assert(namespace_sync(&names) == FSD_ERR_IO && synced == 5);
  assert(open_count == 0);
  puts("namespace files tests passed");
  return 0;
}
