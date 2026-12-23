#include "fs_test.h"

#include <log.h>
#include <string.h>
#include <syscall.h>
#include <fsd/client.h>

#define MAX_DEPTH 12
#define MAX_PATH 512
// Only the end of larger files is read.
#define WHOLE_LIMIT (1024 * 1024)
#define TAIL_SIZE (64 * 1024)
// Many, to show whether anything is leaked.
#define ROUNDS 100
#define MANY_FILES 5000

static uint32_t root;
static uint8_t data[FSD_MAX_PAYLOAD_LEN];

static bool fails(uint32_t directory, const char* path, uint32_t flags,
                  int expected) {
  uint32_t channel;
  return fsd_client_open(directory, path, flags, &channel, NULL) == expected;
}

static int test_paths(void) {
  if (!fails(root, "missing", 0, FSD_ERR_NOT_FOUND) ||
      !fails(root, "empty/x", 0, FSD_ERR_NOT_DIR) ||
      !fails(root, "empty", FSD_OPEN_DIRECTORY, FSD_ERR_NOT_DIR) ||
      !fails(root, "link", 0, FSD_ERR_NOT_SUPPORTED) ||
      !fails(root, "pipe", 0, FSD_ERR_NOT_SUPPORTED) ||
      !fails(root, "empty", FSD_OPEN_WRITE, FSD_ERR_READ_ONLY) ||
      !fails(root, "new", FSD_OPEN_CREATE, FSD_ERR_READ_ONLY)) {
    return 1;
  }
  // A directory gives no access to what is above it.
  uint32_t directory;
  uint32_t file;
  if (fsd_client_open(root, "deep/a", 0, &directory, NULL) != FSD_SUCCESS ||
      !fails(directory, "..", 0, FSD_ERR_ACCESS_DENIED) ||
      !fails(directory, "b/../../..", 0, FSD_ERR_ACCESS_DENIED) ||
      !fails(directory, "/empty", 0, FSD_ERR_NOT_FOUND) ||
      fsd_client_open(directory, "b/c/d/e/f/g/h/end", 0, &file, NULL) !=
          FSD_SUCCESS) {
    return 2;
  }
  fsd_client_close(directory);
  size_t size;
  if (fsd_client_read(file, 0, data, sizeof(data), &size) != FSD_SUCCESS ||
      size != 5 || memcmp(data, "deep\n", 5) != 0 ||
      fsd_client_read(file, 5, data, sizeof(data), &size) != FSD_SUCCESS ||
      size != 0 ||
      fsd_client_write(file, 0, data, 1, &size) != FSD_ERR_READ_ONLY) {
    return 3;
  }
  fsd_client_close(file);
  return 0;
}

static int test_many(void) {
  for (int i = 0; i < ROUNDS; ++i) {
    uint32_t file;
    if (fsd_client_open(root, "one-byte", 0, &file, NULL) != FSD_SUCCESS ||
        !fails(root, "missing", 0, FSD_ERR_NOT_FOUND)) {
      return 4;
    }
    fsd_client_close(file);
  }
  return 0;
}

// A client which opens all it can leaves some for others.
static int test_limit(void) {
  static uint32_t files[MANY_FILES];
  uint32_t client;
  uint32_t file;
  size_t opened = 0;
  if (fsd_client_open(root, "/", FSD_OPEN_NEW_CLIENT, &client, NULL) !=
      FSD_SUCCESS) {
    return 5;
  }
  while (opened < MANY_FILES &&
         fsd_client_open(client, "one-byte", 0, &files[opened], NULL) ==
             FSD_SUCCESS) {
    ++opened;
  }
  log_line("systemtest: had %u files open at once", (unsigned)opened);
  if (opened < 1000 || opened == MANY_FILES ||
      !fails(client, "one-byte", 0, FSD_ERR_NO_SPACE) ||
      fsd_client_open(root, "one-byte", 0, &file, NULL) != FSD_SUCCESS) {
    return 5;
  }
  fsd_client_close(file);
  fsd_client_close(client);
  for (size_t i = 0; i < opened; ++i) {
    size_t size;
    if (fsd_client_read(files[i], 0, data, 1, &size) != FSD_SUCCESS ||
        size != 1 || data[0] != 'x') {
      return 6;
    }
    fsd_client_close(files[i]);
  }
  return 0;
}

static bool hash_file(uint32_t file, uint64_t size, uint32_t* hash) {
  uint64_t offset = size > WHOLE_LIMIT ? size - TAIL_SIZE : 0;
  *hash = 0x811c9dc5;
  for (;;) {
    size_t count;
    if (fsd_client_read(file, offset, data, sizeof(data), &count) !=
        FSD_SUCCESS) {
      return false;
    }
    if (count == 0) {
      return offset == size;
    }
    for (size_t i = 0; i < count; ++i) {
      *hash = (*hash ^ data[i]) * 0x01000193;
    }
    offset += count;
  }
}

// Log everything in a directory. path has room for MAX_PATH characters, and
// already holds the directory's own.
static bool log_tree(uint32_t directory, char* path, int depth) {
  size_t length = strlen(path);
  uint64_t cookie = 0;
  for (;;) {
    // One at a time, to keep the stack small.
    struct fsd_dirent entry;
    size_t count;
    if (depth == MAX_DEPTH || fsd_client_readdir(directory, &cookie, &entry, 1,
                                                 &count) != FSD_SUCCESS) {
      return false;
    }
    if (count == 0) {
      return true;
    }
    if (length + 1 + entry.name_len >= MAX_PATH) {
      return false;
    }
    path[length] = '/';
    strlcpy(path + length + 1, entry.name, MAX_PATH - length - 1);

    if (entry.type == FSD_NODE_SYMLINK || entry.type == FSD_NODE_OTHER) {
      log_line("systemtest: found %s %s", path,
               entry.type == FSD_NODE_SYMLINK ? "symlink" : "other");
    } else {
      uint32_t channel;
      struct fsd_attr attr;
      if (fsd_client_open(directory, entry.name, 0, &channel, &attr) !=
              FSD_SUCCESS ||
          attr.type != entry.type || attr.inode != entry.inode) {
        return false;
      }
      bool ok;
      if (entry.type == FSD_NODE_DIR) {
        log_line("systemtest: found %s directory", path);
        ok = log_tree(channel, path, depth + 1);
      } else {
        uint32_t hash;
        ok = hash_file(channel, attr.size, &hash);
        log_line("systemtest: found %s file %u %08x", path, (unsigned)attr.size,
                 hash);
      }
      fsd_client_close(channel);
      if (!ok) {
        return false;
      }
    }
    path[length] = '\0';
  }
}

int fs_test(uint32_t root_channel, bool* is_test) {
  root = root_channel;
  uint32_t file;
  *is_test =
      fsd_client_open(root, "fs-test/hello.txt", 0, &file, NULL) == FSD_SUCCESS;
  if (!*is_test) {
    return 0;
  }
  fsd_client_close(file);
  int failed_step = test_paths();
  if (failed_step == 0) {
    failed_step = test_many();
  }
  static bool limit_tested;
  if (failed_step == 0 && !limit_tested) {
    limit_tested = true;  // Once is enough, as this is slow.
    failed_step = test_limit();
  }
  if (failed_step == 0) {
    log_line("systemtest: checking files");
    char path[MAX_PATH] = "";
    failed_step = log_tree(root, path, 0) ? 0 : 7;
  }
  return failed_step;
}
