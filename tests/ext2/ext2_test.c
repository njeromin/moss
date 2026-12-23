/* Host test of ext2d's reader. It compares images with the files they were made
 from, and then checks that damaged images do no harm. Run from the repository
 root, with a directory which does not exist yet:
 python3 tests/ext2/test_image.py create /tmp/ext2 && \
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Iuserspace/services/ext2d -Iuserspace/libs/libfsd/include tests/ext2/ext2_test.c \
 userspace/services/ext2d/ext2.c -o /tmp/ext2_test && /tmp/ext2_test /tmp/ext2
 */
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fsd/cache.h>
#include "ext2.h"

#define GUARD 0xa5

static uint8_t* disk;
static size_t disk_size;
static uint64_t reads;

int cache_read(uint64_t offset, void* out, size_t length) {
  // The reader must check positions itself, even on damaged disks.
  assert(offset <= disk_size && length <= disk_size - offset);
  memcpy(out, disk + offset, length);
  ++reads;
  return FSD_SUCCESS;
}

static void load(const char* path) {
  int fd = open(path, O_RDONLY);
  struct stat info;
  assert(fd >= 0 && fstat(fd, &info) == 0);
  disk_size = (size_t)info.st_size;
  free(disk);
  disk = malloc(disk_size);
  assert(disk != NULL && read(fd, disk, disk_size) == (ssize_t)disk_size);
  close(fd);
}

static int open_path(const struct ext2* fs, const struct ext2_inode* parent,
                     const char* name, struct ext2_inode* inode) {
  uint32_t number;
  int err = ext2_lookup(fs, parent, name, &number);
  return err == FSD_SUCCESS ? ext2_get_inode(fs, number, inode) : err;
}

static void compare_file(const struct ext2* fs, const struct ext2_inode* inode,
                         const char* path) {
  int fd = open(path, O_RDONLY);
  struct stat info;
  assert(fd >= 0 && fstat(fd, &info) == 0);
  assert(inode->size == (uint64_t)info.st_size);
  assert(inode->permissions == (info.st_mode & 07777));
  static uint8_t expected[10001];
  static uint8_t actual[10001];
  // An odd size, so that reads start and end anywhere in blocks.
  for (uint64_t offset = 0; offset <= inode->size; offset += 9973) {
    ssize_t size = pread(fd, expected, 9973, (off_t)offset);
    size_t count;
    memset(actual, GUARD, sizeof(actual));
    assert(ext2_read(fs, inode, offset, actual, 9973, &count) == FSD_SUCCESS);
    assert(size >= 0 && count == (size_t)size);
    assert(memcmp(actual, expected, count) == 0 && actual[count] == GUARD);
  }
  size_t count = 1;
  assert(ext2_read(fs, inode, inode->size, actual, 1, &count) == FSD_SUCCESS &&
         count == 0);
  assert(ext2_read(fs, inode, UINT64_MAX, actual, 1, &count) == FSD_SUCCESS &&
         count == 0);
  close(fd);
}

static uint32_t type_of(mode_t mode) {
  return S_ISREG(mode)   ? FSD_NODE_FILE
         : S_ISDIR(mode) ? FSD_NODE_DIR
         : S_ISLNK(mode) ? FSD_NODE_SYMLINK
                         : FSD_NODE_OTHER;
}

static size_t compare_directory(const struct ext2* fs,
                                const struct ext2_inode* directory,
                                const char* path, size_t batch) {
  size_t found = 0;
  size_t total = 0;
  uint64_t cookie = 0;
  for (;;) {
    struct fsd_dirent entries[16];
    size_t count;
    assert(ext2_list(fs, directory, &cookie, entries, batch, &count) ==
           FSD_SUCCESS);
    if (count == 0) {
      break;
    }
    for (size_t i = 0; i < count; ++i) {
      const char* name = entries[i].name;
      assert(strlen(name) == entries[i].name_len);
      if (strcmp(name, "lost+found") == 0) {
        continue;
      }
      ++found;
      char child_path[4096];
      snprintf(child_path, sizeof(child_path), "%s/%s", path, name);
      struct stat info;
      assert(lstat(child_path, &info) == 0);
      struct ext2_inode child;
      assert(open_path(fs, directory, name, &child) == FSD_SUCCESS);
      assert(child.type == type_of(info.st_mode));
      assert(entries[i].type == child.type);
      if (child.type == FSD_NODE_DIR) {
        total += compare_directory(fs, &child, child_path, batch);
      } else if (child.type == FSD_NODE_FILE) {
        compare_file(fs, &child, child_path);
      }
    }
  }
  // Nothing is missing.
  DIR* host = opendir(path);
  assert(host != NULL);
  for (struct dirent* entry; (entry = readdir(host)) != NULL;) {
    if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
      assert(found-- != 0);
      ++total;
    }
  }
  assert(found == 0);
  closedir(host);

  // Any cookie is safe, and gives entries which start at or after it.
  for (cookie = 0; cookie < directory->size + 8; cookie += 3) {
    uint64_t next = cookie;
    struct fsd_dirent entry;
    size_t count;
    assert(ext2_list(fs, directory, &next, &entry, 1, &count) == FSD_SUCCESS);
    assert(next >= cookie && (count == 0 || strlen(entry.name) != 0));
  }
  return total;
}

static void check_errors(const struct ext2* fs, const struct ext2_inode* root) {
  uint32_t number;
  struct ext2_inode file;
  assert(ext2_lookup(fs, root, "missing", &number) == FSD_ERR_NOT_FOUND);
  assert(ext2_lookup(fs, root, "empt", &number) == FSD_ERR_NOT_FOUND);
  assert(ext2_lookup(fs, root, "empty-", &number) == FSD_ERR_NOT_FOUND);
  assert(open_path(fs, root, "empty", &file) == FSD_SUCCESS);
  assert(ext2_lookup(fs, &file, "x", &number) == FSD_ERR_NOT_DIR);
}

static void set32(size_t offset, uint32_t value) {
  memcpy(disk + offset, &value, 4);
}

// Damage which random changes are unlikely to cause.
static void check_bounds(const struct ext2* fs, const struct ext2_inode* root) {
  // The table of inodes starts inside the filesystem, but ends outside.
  size_t group = (size_t)(fs->first_block + 1) * fs->block_size;
  uint32_t table;
  memcpy(&table, disk + group + 8, 4);
  struct ext2_inode inode;
  assert(ext2_get_inode(fs, 11, &inode) == FSD_SUCCESS);
  set32(group + 8, fs->block_count - 1);
  assert(ext2_get_inode(fs, fs->block_size / fs->inode_size + 1, &inode) ==
         FSD_ERR_CORRUPT);
  set32(group + 8, table);
  assert(ext2_get_inode(fs, 0, &inode) == FSD_ERR_CORRUPT);
  assert(ext2_get_inode(fs, fs->inode_count + 1, &inode) == FSD_ERR_CORRUPT);

  // The last entry of a directory's block has the wrong length.
  size_t block = (size_t)root->pointers[0] * fs->block_size;
  size_t last = 0;
  uint16_t length;
  for (;;) {
    memcpy(&length, disk + block + last + 4, 2);
    if (last + length == fs->block_size) {
      break;
    }
    last += length;
  }
  const uint16_t lengths[] = {0,
                              4,
                              (uint16_t)(length - 2),
                              (uint16_t)(length - 4),
                              (uint16_t)(length + 4),
                              0xfffc};
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
    memcpy(disk + block + last + 4, &lengths[i], 2);
    uint32_t number;
    assert(ext2_lookup(fs, root, "missing", &number) == FSD_ERR_CORRUPT);
    uint64_t cookie = last;
    struct fsd_dirent entries[2];
    size_t count;
    assert(ext2_list(fs, root, &cookie, entries, 2, &count) == FSD_ERR_CORRUPT);
  }
  memcpy(disk + block + last + 4, &length, 2);

  // The first one, which is ".", has a name which does not fit in it.
  uint32_t number;
  disk[block + 6] = 5;
  memcpy(disk + block + 8, "aaaa", 4);
  assert(ext2_lookup(fs, root, "missing", &number) == FSD_ERR_CORRUPT);
  disk[block + 6] = 1;
  memcpy(disk + block + 8, ".\0\0", 4);
  assert(ext2_lookup(fs, root, "missing", &number) == FSD_ERR_NOT_FOUND);
}

// Use whatever can still be reached, up to a limit.
static void explore(const struct ext2* fs, const struct ext2_inode* node,
                    int depth, uint64_t limit) {
  static uint8_t data[5000];
  uint64_t offsets[] = {0,       12 * 1024 + 5, 300 * 1024,
                        5 << 20, 70 << 20,      node->size - 1};
  for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
    size_t count;
    ext2_read(fs, node, offsets[i], data, sizeof(data), &count);
    assert(count <= sizeof(data));
  }
  uint64_t cookie = 0;
  while (node->type == FSD_NODE_DIR && depth < 12 && reads < limit) {
    struct fsd_dirent entries[13];
    size_t count;
    uint64_t before = cookie;
    if (ext2_list(fs, node, &cookie, entries, 13, &count) != FSD_SUCCESS ||
        count == 0) {
      break;
    }
    assert(cookie > before && count <= 13);
    for (size_t i = 0; i < count && reads < limit; ++i) {
      assert(strlen(entries[i].name) == entries[i].name_len);
      struct ext2_inode child;
      if (open_path(fs, node, entries[i].name, &child) == FSD_SUCCESS) {
        explore(fs, &child, depth + 1, limit);
      }
    }
  }
}

static size_t damage(const char* path, unsigned rounds) {
  load(path);
  uint8_t* original = malloc(disk_size);
  assert(original != NULL);
  memcpy(original, disk, disk_size);
  // Blocks which hold more than zeros, where changes are likely to matter.
  size_t* used = malloc(disk_size / 1024 * sizeof(size_t));
  size_t used_count = 0;
  for (size_t i = 0; i < disk_size; i += 1024) {
    bool zero = true;
    for (size_t j = 0; j < 1024 && zero; ++j) {
      zero = disk[i + j] == 0;
    }
    if (!zero) {
      used[used_count++] = i;
    }
  }
  static const uint32_t values[] = {
      0, 1, 2, 11, 0x7fffffff, 0x80000000, 0xffffffff, 0xffff, 0xf000, 0x40000};
  size_t mounted = 0;
  for (unsigned round = 0; round < rounds; ++round) {
    size_t changed[64];
    size_t count = 1 + (size_t)rand() % 64;
    for (size_t i = 0; i < count; ++i) {
      // A quarter in the superblock and groups, and most in the inodes and
      // directories, which are near the start.
      size_t choice = (size_t)rand() % 8;
      size_t block = choice == 0  ? 1024
                     : choice < 6 ? used[(size_t)rand() % 80 % used_count]
                                  : used[(size_t)rand() % used_count];
      size_t offset = block + (size_t)rand() % 256 * 4;
      if (choice == 0) {
        offset = block + (size_t)rand() % 26 * 4;
        // Mostly keep the magic, revision and features, or nothing is tested.
        size_t field = offset - block;
        if ((field == 56 || field == 76 || field == 96) && rand() % 32 != 0) {
          offset = block + 4;
        }
      }
      uint32_t value;
      memcpy(&value, disk + offset, 4);
      switch (rand() % 4) {
        case 0:
          value = values[(size_t)rand() % 10];
          break;
        case 1:
          value ^= 1u << (rand() % 32);
          break;
        case 2:
          value += (uint32_t)(rand() % 9 - 4);
          break;
        default:
          value = (uint32_t)rand() % (uint32_t)(disk_size / 1024);
          break;
      }
      memcpy(disk + offset, &value, 4);
      changed[i] = offset;
    }
    struct ext2 fs;
    struct ext2_inode root;
    reads = 0;
    if (ext2_mount(&fs, disk_size) == FSD_SUCCESS &&
        ext2_get_inode(&fs, EXT2_ROOT_INODE, &root) == FSD_SUCCESS) {
      ++mounted;
      explore(&fs, &root, 0, 20000);
    }
    for (size_t i = 0; i < count; ++i) {
      memcpy(disk + changed[i], original + changed[i], 4);
    }
  }
  assert(memcmp(disk, original, disk_size) == 0);
  free(original);
  free(used);
  return mounted;
}

int main(int argc, char** argv) {
  assert(argc >= 2);
  unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 3000;
  char path[4096];
  char tree[4096];
  snprintf(tree, sizeof(tree), "%s/tree", argv[1]);
  struct ext2 fs;
  struct ext2_inode root;
  static const char* const names[] = {"1k", "2k", "4k"};
  for (size_t i = 0; i < 3; ++i) {
    snprintf(path, sizeof(path), "%s/%s.img", argv[1], names[i]);
    load(path);
    assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS);
    assert(fs.block_size == 1024u << i && fs.has_types == (i != 1));
    assert(ext2_get_inode(&fs, EXT2_ROOT_INODE, &root) == FSD_SUCCESS);
    size_t total = compare_directory(&fs, &root, tree, 1);
    assert(total > 100 && compare_directory(&fs, &root, tree, 13) == total);
    check_errors(&fs, &root);
    check_bounds(&fs, &root);
    // The disk is smaller than the filesystem says.
    assert(ext2_mount(&fs, disk_size - 1) == FSD_ERR_CORRUPT);
    assert(ext2_mount(&fs, 1024) == FSD_ERR_NOT_FOUND);
    size_t mounted = damage(path, rounds);
    assert(mounted > rounds / 10);
    printf("%s: %zu files match, %zu of %u damaged images were mounted\n",
           names[i], total, mounted, rounds);
  }
  snprintf(path, sizeof(path), "%s/ext4.img", argv[1]);
  load(path);
  assert(ext2_mount(&fs, disk_size) == FSD_ERR_NOT_SUPPORTED);
  snprintf(path, sizeof(path), "%s/blank.img", argv[1]);
  load(path);
  assert(ext2_mount(&fs, disk_size) == FSD_ERR_NOT_FOUND);
  printf("ext2 tests passed.\n");
  return 0;
}
