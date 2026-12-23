/* Host test of writing by ext2d. It compares files with a model of them, checks the
 filesystem with e2fsck after every single write of many changes, as if the machine
 had stopped there, and then writes to damaged images. Needs mke2fs and e2fsck. Run
 from the repository root, once for each block size, with a directory for images:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Iuserspace/services/ext2d -Iuserspace/libs/libfsd/include tests/ext2/write_test.c \
 tests/ext2/disk.c userspace/services/ext2d/ext2.c \
 userspace/services/ext2d/write.c \
 -o /tmp/ext2_write_test && /tmp/ext2_write_test /tmp 1024 [seed]
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "disk.h"
#include "ext2.h"

#define FILES 6
#define MAX_SIZE (700 * 1024)

struct model {
  uint32_t number;
  size_t size;
  uint8_t* data;
};

static struct ext2 fs;
static struct model files[FILES];
static struct model before;  // The file being changed, before that.

static void read_whole(struct model* file, uint8_t* out, uint64_t* size) {
  struct ext2_inode inode;
  assert(ext2_get_inode(&fs, file->number, &inode) == FSD_SUCCESS);
  *size = inode.size;
  assert(inode.size <= MAX_SIZE);
  size_t actual;
  assert(ext2_read(&fs, &inode, 0, out, MAX_SIZE, &actual) == FSD_SUCCESS);
  assert(actual == inode.size);
}

static void compare(void) {
  static uint8_t data[MAX_SIZE];
  for (size_t i = 0; i < FILES; ++i) {
    uint64_t size;
    read_whole(&files[i], data, &size);
    assert(size == files[i].size && memcmp(data, files[i].data, size) == 0);
  }
}

// Go back through all states of the disk since the log was cleared, and check each
// as if the machine had stopped then. Afterwards the disk is as it was.
static void check_crashes(size_t changed) {
  static uint8_t data[MAX_SIZE];
  for (size_t i = change_count; i-- != 0;) {
    memcpy(disk + changes[i].offset, changes[i].before, changes[i].length);
    check_image(false);
    for (size_t j = 0; j < FILES; ++j) {
      uint64_t size;
      read_whole(&files[j], data, &size);
      if (j != changed) {
        assert(size == files[j].size && memcmp(data, files[j].data, size) == 0);
        continue;
      }
      // Each byte is an old one, a new one, or zero, but never of another file.
      for (size_t at = 0; at < size; ++at) {
        assert(data[at] == 0 || data[at] == files[j].data[at] ||
               data[at] == before.data[at]);
      }
    }
  }
  for (size_t i = 0; i < change_count; ++i) {
    memcpy(disk + changes[i].offset, changes[i].after, changes[i].length);
  }
}

static size_t pick(size_t limit) {
  return ((size_t)rand() << 16 ^ (size_t)rand()) % limit;
}

static void remember(const struct model* file) {
  before.size = file->size;
  memcpy(before.data, file->data, MAX_SIZE);
}

static bool full;
static bool only_grow;  // To fill the disk.

static void change_file(struct model* file) {
  static uint8_t data[20000];
  size_t actual;
  int choice = only_grow ? 8 + rand() % 8 : rand() % 16;
  if (choice < 2) {
    size_t size = choice == 0 ? 0 : pick(MAX_SIZE);
    int err = ext2_truncate(&fs, file->number, size);
    assert(err == FSD_SUCCESS);
    if (size < file->size) {
      memset(file->data + size, 0, file->size - size);
    }
    file->size = size;
    return;
  }
  size_t length = 1 + pick(choice < 8 ? 3584 : sizeof(data));
  size_t offset = choice < 10   ? file->size
                  : choice < 14 ? pick(file->size + 1)
                                : pick(MAX_SIZE);
  if (offset > MAX_SIZE - length) {
    offset = MAX_SIZE - length;
  }
  for (size_t i = 0; i < length; ++i) {
    data[i] = (uint8_t)(1 + rand() % 255);
  }
  int err = ext2_write(&fs, file->number, offset, data, length, &actual);
  if (err == FSD_ERR_NO_SPACE) {
    full = true;
    assert(actual == 0);
    return;
  }
  assert(err == FSD_SUCCESS && actual != 0 && actual <= length);
  memcpy(file->data + offset, data, actual);
  if (offset + actual > file->size) {
    file->size = offset + actual;
  }
}

static uint32_t find(const char* name) {
  struct ext2_inode root;
  uint32_t number;
  assert(ext2_get_inode(&fs, EXT2_ROOT_INODE, &root) == FSD_SUCCESS);
  assert(ext2_lookup(&fs, &root, name, &number) == FSD_SUCCESS);
  return number;
}

static void load(unsigned block_size, const char* size,
                 const char* options) {
  char command[20000];
  snprintf(command, sizeof(command),
           "i='%s' && mkdir \"$i.tree\" && (cd \"$i.tree\" && touch 0 1 2 3 4 5) && "
           "rm -f \"$i\" && mke2fs -q -t ext2 -b %u %s -d \"$i.tree\" \"$i\" %s "
           "2>/dev/null && rm -r \"$i.tree\"",
           image_path, block_size, options, size);
  assert(system(command) == 0);
  load_image();
  assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS);
  assert(ext2_enable_writing(&fs) == FSD_SUCCESS);
  for (size_t i = 0; i < FILES; ++i) {
    char name[] = {(char)('0' + i), '\0'};
    free(files[i].data);
    files[i] = (struct model){find(name), 0, calloc(1, MAX_SIZE)};
    assert(files[i].data != NULL);
  }
}

static void sync_and_check(void) {
  assert(ext2_sync(&fs) == FSD_SUCCESS && !fs.changed);
  check_image(true);
}

static void test_random(unsigned rounds, unsigned crash_every) {
  size_t states = 0;
  uint32_t free_blocks = fs.free_blocks;
  for (unsigned round = 0; round < rounds; ++round) {
    only_grow = round / 400 % 2 != 0;
    size_t i = pick(FILES);
    remember(&files[i]);
    logging = round % crash_every == 0;
    change_file(&files[i]);
    logging = false;
    if (change_count != 0) {
      states += change_count;
      check_crashes(i);
      clear_log();
    }
    if (round % 16 == 0) {
      compare();
    }
    if (round % 256 == 0) {
      sync_and_check();
      // Others see the same.
      assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS && fs.clean);
      assert(ext2_enable_writing(&fs) == FSD_SUCCESS);
    }
  }
  compare();
  only_grow = false;
  for (size_t i = 0; i < FILES; ++i) {
    assert(ext2_truncate(&fs, files[i].number, 0) == FSD_SUCCESS);
    memset(files[i].data, 0, MAX_SIZE);
    files[i].size = 0;
  }
  // Nothing is lost.
  assert(fs.free_blocks == free_blocks);
  sync_and_check();
  printf("%u: %u random changes, stopped at %zu points%s\n", fs.block_size,
         rounds, states, full ? ", with the disk full at times" : "");
}

// Around the ends of the direct blocks and of each tree, with the file empty
// otherwise. They are far beyond the size of the disk.
static void test_large(void) {
  uint64_t fanout = fs.block_size / 4;
  uint64_t edges[] = {12, 12 + fanout, 12 + fanout + fanout * fanout,
                      12 + fanout + fanout * fanout + fanout * fanout * fanout};
  uint32_t number = files[0].number;
  uint32_t free_blocks = fs.free_blocks;
  static uint8_t data[10000];
  static uint8_t back[10000];
  size_t actual;
  struct ext2_inode inode;
  memset(data, 7, sizeof(data));
  logging = true;
  for (size_t i = 0; i < 4; ++i) {
    uint64_t offset = edges[i] * fs.block_size - 5000;
    if (offset > UINT64_C(1) << 40) {
      break;
    }
    assert(ext2_write(&fs, number, offset, data, sizeof(data), &actual) ==
           FSD_SUCCESS);
    size_t expected = i == 3 ? 5000 : sizeof(data);
    assert(actual == expected);
    assert(ext2_get_inode(&fs, number, &inode) == FSD_SUCCESS);
    assert(inode.size == offset + expected);
    assert(ext2_read(&fs, &inode, offset, back, sizeof(back), &actual) ==
               FSD_SUCCESS &&
           actual == expected && memcmp(data, back, expected) == 0);
    // What comes before it is a hole.
    assert(ext2_read(&fs, &inode, offset - 2000, back, 2000, &actual) ==
               FSD_SUCCESS &&
           actual == 2000 && back[0] == 0 && back[1999] == 0);
  }
  // Every way to cut each tree.
  for (size_t i = 4; i-- != 0;) {
    for (int part = 2; part >= -2; --part) {
      uint64_t size = edges[i] * fs.block_size + (uint64_t)(part * 2500);
      if (size < inode.size) {
        assert(ext2_truncate(&fs, number, size) == FSD_SUCCESS);
        assert(ext2_get_inode(&fs, number, &inode) == FSD_SUCCESS);
        assert(inode.size == size);
      }
    }
  }
  logging = false;
  // The state after each write, without comparing files.
  for (size_t i = change_count; i-- != 0;) {
    memcpy(disk + changes[i].offset, changes[i].before, changes[i].length);
    check_image(false);
  }
  for (size_t i = 0; i < change_count; ++i) {
    memcpy(disk + changes[i].offset, changes[i].after, changes[i].length);
  }
  printf("%u: large files, stopped at %zu points\n", fs.block_size, change_count);
  clear_log();
  assert(ext2_truncate(&fs, number, 0) == FSD_SUCCESS);
  assert(fs.free_blocks == free_blocks);
  assert(ext2_write(&fs, number, UINT64_MAX - 5, data, 100, &actual) ==
         FSD_ERR_TOO_LARGE);
  assert(ext2_truncate(&fs, number, UINT64_MAX) == FSD_ERR_TOO_LARGE);
  sync_and_check();
}

static void test_rules(void) {
  uint32_t number = files[1].number;
  size_t actual;
  uint8_t back[600];
  struct ext2_inode inode;

  // The time, and what comes after the end of a file.
  assert(ext2_write(&fs, number, 0, "0123456789", 10, &actual) == FSD_SUCCESS);
  assert(ext2_get_inode(&fs, number, &inode) == FSD_SUCCESS);
  int64_t precision = fs.inode_size > 128 ? 1 : 1000000000;
  assert(inode.modified == (int64_t)DATE / precision * precision);
  memset(disk + (size_t)inode.pointers[0] * fs.block_size + 10, 0xee, 500);
  assert(ext2_write(&fs, number, 300, "x", 1, &actual) == FSD_SUCCESS);
  assert(ext2_get_inode(&fs, number, &inode) == FSD_SUCCESS);
  assert(ext2_read(&fs, &inode, 0, back, 600, &actual) == FSD_SUCCESS);
  assert(actual == 301 && memcmp(back, "0123456789", 10) == 0);
  for (size_t i = 10; i < 300; ++i) {
    assert(back[i] == 0);
  }
  // Without a clock, the time stays.
  date = 0;
  assert(ext2_write(&fs, number, 0, "a", 1, &actual) == FSD_SUCCESS);
  assert(ext2_get_inode(&fs, number, &inode) == FSD_SUCCESS);
  assert(inode.modified == (int64_t)DATE / precision * precision);
  date = DATE;

  assert(ext2_write(&fs, EXT2_ROOT_INODE, 0, "a", 1, &actual) ==
             FSD_ERR_NOT_SUPPORTED &&
         ext2_truncate(&fs, EXT2_ROOT_INODE, 0) == FSD_ERR_NOT_SUPPORTED);

  // It is marked as changed before anything else happens, and only while it is.
  sync_and_check();
  struct ext2 other;
  assert(ext2_mount(&other, disk_size) == FSD_SUCCESS && other.clean);
  flushes = 0;
  assert(ext2_sync(&fs) == FSD_SUCCESS && flushes == 0);
  logging = true;
  assert(ext2_write(&fs, number, 0, "b", 1, &actual) == FSD_SUCCESS);
  logging = false;
  assert(changes[0].offset == 1024 + 58 && flushes == 1);
  clear_log();
  assert(ext2_mount(&other, disk_size) == FSD_SUCCESS && !other.clean);
  assert(ext2_enable_writing(&other) == FSD_ERR_READ_ONLY && !other.writable);
  assert(ext2_write(&other, number, 0, "c", 1, &actual) == FSD_ERR_READ_ONLY &&
         ext2_truncate(&other, number, 0) == FSD_ERR_READ_ONLY);

  // Unknown features allow reading only.
  sync_and_check();
  disk[1024 + 100] |= 4;
  assert(ext2_mount(&other, disk_size) == FSD_SUCCESS);
  assert(ext2_enable_writing(&other) == FSD_ERR_NOT_SUPPORTED);
  disk[1024 + 100] &= (uint8_t)~4;
  assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS &&
         ext2_enable_writing(&fs) == FSD_SUCCESS);
}

// The disk fails after any number of writes. Nothing is written after that.
static void test_failures(void) {
  uint8_t* original = malloc(disk_size);
  assert(original != NULL);
  memcpy(original, disk, disk_size);
  static uint8_t data[9000];
  size_t total = 0;
  for (size_t allowed = 0;; ++allowed) {
    memcpy(disk, original, disk_size);
    assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS &&
           ext2_enable_writing(&fs) == FSD_SUCCESS);
    uint32_t number = files[2].number;
    size_t actual;
    writes_left = allowed;
    int err = ext2_write(&fs, number, 11 * fs.block_size, data, sizeof(data),
                         &actual);
    if (err == FSD_SUCCESS) {
      err = ext2_truncate(&fs, number, 12 * fs.block_size + 1);
    }
    if (err == FSD_SUCCESS) {
      err = ext2_sync(&fs);
    }
    bool failed = writes_left == 0 && err != FSD_SUCCESS;
    writes_left = SIZE_MAX;
    if (!failed) {
      assert(err == FSD_SUCCESS);
      break;
    }
    ++total;
    assert(err == FSD_ERR_IO && !fs.writable);
    assert(ext2_write(&fs, number, 0, data, 1, &actual) == FSD_ERR_READ_ONLY);
    assert(ext2_sync(&fs) == FSD_SUCCESS);
    struct ext2 other;
    assert(ext2_mount(&other, disk_size) == FSD_SUCCESS);
    assert(allowed == 0 || !other.clean);
    check_image(false);
  }
  memcpy(disk, original, disk_size);
  free(original);
  assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS &&
         ext2_enable_writing(&fs) == FSD_SUCCESS);
  printf("%u: the disk failed at %zu points\n", fs.block_size, total);
}

// Write to images with random damage, which must only do no harm to ext2d.
static void test_damage(unsigned rounds) {
  uint8_t* original = malloc(disk_size);
  assert(original != NULL);
  memcpy(original, disk, disk_size);
  size_t used = 0;
  static size_t blocks[1 << 16];
  for (size_t i = 0; i < disk_size; i += 1024) {
    for (size_t j = 0; j < 1024; ++j) {
      if (disk[i + j] != 0) {
        blocks[used++] = i;
        break;
      }
    }
  }
  size_t mounted = 0;
  size_t stopped = 0;
  for (unsigned round = 0; round < rounds; ++round) {
    memcpy(disk, original, disk_size);
    for (int i = rand() % 48; i >= 0; --i) {
      size_t offset = blocks[pick(used < 60 || i % 4 == 0 ? used : 60)] +
                      pick(256) * 4;
      if (offset >= 1024 && offset < 1024 + 104 && rand() % 8 != 0) {
        continue;
      }
      uint32_t value = rand() % 2 ? (uint32_t)pick(disk_size / fs.block_size)
                                  : (uint32_t)pick(SIZE_MAX);
      memcpy(disk + offset, &value, 4);
    }
    struct ext2 damaged;
    if (ext2_mount(&damaged, disk_size) != FSD_SUCCESS ||
        ext2_enable_writing(&damaged) != FSD_SUCCESS) {
      continue;
    }
    ++mounted;
    for (int i = 0; i < 40; ++i) {
      static uint8_t data[20000];
      uint32_t number = files[pick(FILES)].number;
      size_t actual;
      if (rand() % 3 == 0) {
        ext2_truncate(&damaged, number, pick(MAX_SIZE * 2));
      } else {
        ext2_write(&damaged, number, pick(MAX_SIZE * 2), data,
                   pick(sizeof(data)), &actual);
      }
    }
    ext2_sync(&damaged);
    stopped += !damaged.writable;
  }
  memcpy(disk, original, disk_size);
  free(original);
  assert(mounted > rounds / 20 && stopped != 0);
  printf("%u: wrote to %zu damaged images, and stopped for %zu\n", fs.block_size,
         mounted, stopped);
}

int main(int argc, char** argv) {
  assert(argc >= 3);
  unsigned block_size = (unsigned)atoi(argv[2]);
  unsigned seed = argc > 3 ? (unsigned)atoi(argv[3]) : 1;
  srand(seed);
  setvbuf(stdout, NULL, _IOLBF, 0);
  snprintf(image_path, sizeof(image_path), "%s/write-%u-%u.img", argv[1],
           block_size, seed);
  before.data = malloc(MAX_SIZE);
  assert(before.data != NULL);
  // The 1k image has groups of only 1 MiB.
  load(block_size, "3M", block_size == 1024 ? "-g 1024 -N 64" : "-N 64");
  test_rules();
  test_large();
  // Here the files do not all fit at once.
  load(block_size, "1536K",
       block_size == 1024 ? "-g 1024 -N 64" : "-N 64 -I 128");
  test_failures();
  test_random(6000, 40);
  assert(full);
  // With something in the files.
  for (int i = 0; i < 60; ++i) {
    change_file(&files[pick(FILES)]);
  }
  sync_and_check();
  test_damage(3000);
  unlink(image_path);
  printf("%u: passed, with %zu runs of e2fsck\n", block_size, checks);
  return 0;
}
