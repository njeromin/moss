/* Host test of creating and removing files by ext2d. It compares the filesystem with
 a model of it. After every single write of many changes, as if the machine had stopped
 there, e2fsck has to be able to repair it by itself without losing anything else.
 Needs mke2fs, debugfs and e2fsck. Run from the repository root, once for each block
 size, with a directory for images:
 cc -std=gnu11 -g -O1 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Iuserspace/services/ext2d -Iuserspace/libs/libfsd/include tests/ext2/names_test.c \
 tests/ext2/disk.c userspace/services/ext2d/ext2.c \
 userspace/services/ext2d/names.c userspace/services/ext2d/write.c \
 -o /tmp/ext2_names_test && /tmp/ext2_names_test /tmp 1024 [seed]
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "disk.h"
#include "ext2.h"

#define NODES 150
#define MAX_SIZE 30000
#define MAX_OPEN 4

// Everything which should exist. The first is the root.
struct node {
  bool used;
  bool is_dir;
  uint32_t number;
  size_t parent;
  size_t size;
  uint8_t seed;
  char name[256];
};

static struct ext2 fs;
static struct node nodes[NODES];
// Removed files which are still used.
static struct node orphans[MAX_OPEN];
static size_t orphan_count;
static bool seen[NODES];
// Those which can be missing, or empty, as they were just being changed.
static bool optional[NODES];
// The same directory under a new name, while it has both.
static size_t moved_from;
static size_t moved_to;

static size_t pick(size_t limit) {
  return ((size_t)rand() << 16 ^ (size_t)rand()) % limit;
}

static uint8_t content(uint8_t seed, size_t at) {
  return (uint8_t)(1 + (seed + at * 7) % 255);
}

static int lookup(uint32_t directory, const char* name, uint32_t* number) {
  struct ext2_inode inode;
  int err = ext2_get_inode(&fs, directory, &inode);
  return err == FSD_SUCCESS ? ext2_lookup(&fs, &inode, name, number) : err;
}

static void check_file(const struct node* node, bool can_be_empty) {
  static uint8_t data[MAX_SIZE + 1];
  struct ext2_inode inode;
  size_t actual;
  assert(ext2_get_inode(&fs, node->number, &inode) == FSD_SUCCESS);
  assert(inode.type == FSD_NODE_FILE);
  if (can_be_empty && inode.size == 0) {
    return;
  }
  assert(inode.size == node->size);
  assert(ext2_read(&fs, &inode, 0, data, sizeof(data), &actual) == FSD_SUCCESS &&
         actual == node->size);
  for (size_t i = 0; i < actual; ++i) {
    assert(data[i] == content(node->seed, i));
  }
}

// Compare a directory, and everything in it.
static void walk(size_t directory, bool top) {
  struct ext2_inode inode;
  assert(ext2_get_inode(&fs, nodes[directory].number, &inode) == FSD_SUCCESS);
  assert(inode.type == FSD_NODE_DIR);
  uint32_t links = 2;
  size_t parent = directory == moved_to ? moved_from : directory;
  uint64_t cookie = 0;
  size_t count;
  do {
    struct fsd_dirent entries[7];
    assert(ext2_list(&fs, &inode, &cookie, entries, 7, &count) == FSD_SUCCESS);
    for (size_t i = 0; i < count; ++i) {
      links += entries[i].type == FSD_NODE_DIR;
      if (top && strcmp(entries[i].name, "lost+found") == 0) {
        continue;
      }
      size_t node = 1;
      while (node < NODES && !(nodes[node].used && !seen[node] &&
                               nodes[node].parent == parent &&
                               nodes[node].number == entries[i].inode &&
                               strcmp(nodes[node].name, entries[i].name) == 0)) {
        ++node;
      }
      if (node == NODES) {
        printf("unexpected %s\n", entries[i].name);
        abort();
      }
      seen[node] = true;
      assert(entries[i].type ==
             (nodes[node].is_dir ? FSD_NODE_DIR : FSD_NODE_FILE));
      if (nodes[node].is_dir) {
        walk(node, false);
      } else {
        check_file(&nodes[node], optional[node]);
      }
    }
  } while (count != 0);
  assert(inode.links == links);
}

static void compare(void) {
  memset(seen, 0, sizeof(seen));
  walk(0, true);
  for (size_t i = 1; i < NODES; ++i) {
    assert(!nodes[i].used || seen[i] || optional[i]);
  }
}

// Repair every state of the disk since the log was cleared, and compare that. Afterwards
// the disk is as it was. During a rename, one of the two names has to be there, and for
// files the new one if it was before. Returns how often e2fsck needed help.
static size_t check_crashes(size_t changed, size_t renamed, size_t replaced) {
  size_t helped = 0;
  optional[changed] = optional[renamed] = optional[replaced] = true;
  struct ext2 saved = fs;
  uint8_t* last = disk;
  uint8_t* state = malloc(disk_size);
  assert(state != NULL);
  memcpy(state, disk, disk_size);
  for (size_t i = change_count; i-- != 0;) {
    memcpy(state + changes[i].offset, changes[i].before, changes[i].length);
    disk = malloc(disk_size);
    assert(disk != NULL);
    memcpy(disk, state, disk_size);
    helped += repair_image(renamed != 0);
    assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS && fs.clean);
    compare();
    if (renamed != 0) {
      assert(seen[changed] || seen[renamed]);
      // Of a directory with two names, e2fsck can remove either.
      assert(replaced == 0 || seen[replaced] != seen[renamed] ||
             (nodes[changed].is_dir && !seen[replaced] && seen[changed]));
    }
    free(disk);
  }
  free(state);
  disk = last;
  fs = saved;
  unlink(image_path);
  memset(optional, 0, sizeof(optional));
  return helped;
}

static size_t free_node(void) {
  size_t i = 1;
  while (i < NODES && nodes[i].used) {
    ++i;
  }
  return i;
}

static size_t pick_node(bool want_dir) {
  for (;;) {
    size_t i = pick(NODES);
    if (nodes[i].used && nodes[i].is_dir == want_dir) {
      return i;
    }
    if (!want_dir && pick(500) == 0) {
      return 0;
    }
  }
}

static void pick_name(char* name) {
  // Long ones make large directories.
  size_t length = rand() % 3 == 0 ? 1 + pick(12) : 150 + pick(106);
  for (size_t i = 0; i < length; ++i) {
    name[i] = (char)('a' + rand() % 26);
  }
  name[length] = '\0';
}

static bool blocks_full;
static bool inodes_full;

static size_t create_one(void) {
  size_t i = free_node();
  if (i == NODES) {
    return 0;
  }
  struct node node = {.used = true, .is_dir = rand() % 5 == 0};
  node.parent = rand() % 3 == 0 ? pick_node(true) : 0;
  pick_name(node.name);
  uint32_t number;
  uint32_t parent = nodes[node.parent].number;
  if (lookup(parent, node.name, &number) == FSD_SUCCESS) {
    assert(ext2_create(&fs, parent, node.name, FSD_NODE_DIR, &number) ==
           FSD_ERR_ALREADY_EXISTS);
    return 0;
  }
  uint32_t free_blocks = fs.free_blocks;
  uint32_t free_inodes = fs.free_inodes;
  int err = ext2_create(&fs, parent, node.name,
                        node.is_dir ? FSD_NODE_DIR : FSD_NODE_FILE,
                        &node.number);
  if (err == FSD_ERR_NO_SPACE) {
    assert(fs.free_blocks == free_blocks && fs.free_inodes == free_inodes);
    assert(lookup(parent, node.name, &number) == FSD_ERR_NOT_FOUND);
    *(free_inodes == 0 ? &inodes_full : &blocks_full) = true;
    return 0;
  }
  assert(err == FSD_SUCCESS && fs.free_inodes == free_inodes - 1);
  nodes[i] = node;
  return i;
}

static void fill(size_t i) {
  static uint8_t data[MAX_SIZE];
  size_t size = rand() % 2 ? pick(2000) : pick(MAX_SIZE);
  uint8_t seed = (uint8_t)rand();
  for (size_t at = 0; at < size; ++at) {
    data[at] = content(seed, at);
  }
  size_t done = 0;
  while (done < size) {
    size_t actual;
    int err = ext2_write(&fs, nodes[i].number, done, data + done, size - done,
                         &actual);
    if (err == FSD_ERR_NO_SPACE) {
      blocks_full = true;
      break;
    }
    assert(err == FSD_SUCCESS);
    done += actual;
  }
  nodes[i].size = done;
  nodes[i].seed = seed;
}

static bool has_children(size_t directory) {
  for (size_t i = 1; i < NODES; ++i) {
    if (nodes[i].used && nodes[i].parent == directory) {
      return true;
    }
  }
  return false;
}

static size_t remove_one(void) {
  bool is_dir = rand() % 5 == 0;
  size_t i = pick_node(is_dir);
  if (i == 0) {
    return 0;
  }
  uint32_t parent = nodes[nodes[i].parent].number;
  uint32_t number;
  bool orphan;
  assert(ext2_unlink(&fs, parent, nodes[i].name, !is_dir, &number, &orphan) ==
         (is_dir ? FSD_ERR_IS_DIR : FSD_ERR_NOT_DIR));
  int err = ext2_unlink(&fs, parent, nodes[i].name, is_dir, &number, &orphan);
  if (is_dir && has_children(i)) {
    assert(err == FSD_ERR_NOT_EMPTY);
    return 0;
  }
  assert(err == FSD_SUCCESS && orphan && number == nodes[i].number);
  if (is_dir) {
    // Nothing can be added to it any more.
    assert(ext2_create(&fs, number, "x", FSD_NODE_FILE, &parent) ==
           FSD_ERR_NOT_FOUND);
  }
  if (!is_dir && orphan_count < MAX_OPEN && rand() % 3 == 0) {
    orphans[orphan_count++] = nodes[i];
  } else {
    assert(ext2_free_inode(&fs, number) == FSD_SUCCESS);
  }
  return i;
}

static bool is_below(size_t node, size_t directory) {
  while (node != 0 && node != directory) {
    node = nodes[node].parent;
  }
  return node == directory;
}

static size_t renames;
static size_t replacements;
static size_t helps;

// Returns the number of points where it was stopped.
static size_t rename_one(bool log) {
  size_t i = pick_node(rand() % 3 == 0);
  size_t slot = free_node();
  if (i == 0 || slot == NODES) {
    return 0;
  }
  struct node node = nodes[i];
  size_t target = 0;
  if (rand() % 2) {
    target = pick_node(rand() % 4 == 0 ? !node.is_dir : node.is_dir);
  }
  if (target != 0) {
    node.parent = nodes[target].parent;
    strcpy(node.name, nodes[target].name);
  } else {
    node.parent = rand() % 3 == 0 ? nodes[i].parent : pick_node(true);
    pick_name(node.name);
    uint32_t number;
    if (lookup(nodes[node.parent].number, node.name, &number) == FSD_SUCCESS) {
      return 0;
    }
  }
  int expected = FSD_SUCCESS;
  if (node.is_dir && is_below(node.parent, i)) {
    expected = FSD_ERR_INVALID_ARG;
  } else if (target != 0 && target != i) {
    if (node.is_dir != nodes[target].is_dir) {
      expected = node.is_dir ? FSD_ERR_NOT_DIR : FSD_ERR_IS_DIR;
    } else if (node.is_dir && has_children(target)) {
      expected = FSD_ERR_NOT_EMPTY;
    }
  }
  uint32_t replaced;
  bool orphan;
  uint32_t free_blocks = fs.free_blocks;
  logging = log;
  int err = ext2_rename(&fs, nodes[nodes[i].parent].number, nodes[i].name,
                        nodes[node.parent].number, node.name, &replaced,
                        &orphan);
  logging = false;
  size_t points = change_count;
  if (err != FSD_SUCCESS || target == i) {
    assert(!orphan && fs.free_blocks == free_blocks);
    assert(err == expected || (expected == FSD_SUCCESS && target == 0 &&
                               err == FSD_ERR_NO_SPACE));
    check_crashes(0, 0, 0);
    clear_log();
    return points;
  }
  assert(expected == FSD_SUCCESS && orphan == (target != 0));
  nodes[slot] = node;
  moved_from = i;
  moved_to = slot;
  size_t helped = check_crashes(i, slot, target);
  moved_from = moved_to = 0;
  clear_log();
  // Only while something has no name, or a directory has two.
  assert(helped <= (node.is_dir ? 3 : target != 0 ? 1 : 0));
  helps += helped;
  ++renames;
  if (target != 0) {
    ++replacements;
    assert(replaced == nodes[target].number);
    if (!node.is_dir && orphan_count < MAX_OPEN && rand() % 3 == 0) {
      orphans[orphan_count++] = nodes[target];
    } else {
      assert(ext2_free_inode(&fs, replaced) == FSD_SUCCESS);
    }
    nodes[target].used = false;
  }
  nodes[i] = node;
  nodes[slot].used = false;
  return points;
}

static void close_orphan(void) {
  if (orphan_count != 0) {
    check_file(&orphans[--orphan_count], false);
    assert(ext2_free_inode(&fs, orphans[orphan_count].number) == FSD_SUCCESS);
  }
}

static void sync_and_check(void) {
  while (orphan_count != 0) {
    // It cannot be marked as clean yet.
    assert(ext2_sync(&fs) == FSD_SUCCESS && fs.changed);
    close_orphan();
  }
  assert(ext2_sync(&fs) == FSD_SUCCESS && !fs.changed);
  check_image(true);
  assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS && fs.clean);
  assert(ext2_enable_writing(&fs) == FSD_SUCCESS);
}

static void load(unsigned block_size, const char* size, const char* options,
                 const char* prepare) {
  char command[20000];
  snprintf(command, sizeof(command),
           "i='%s' && rm -rf \"$i.tree\" && mkdir \"$i.tree\" && "
           "(cd \"$i.tree\" && %s) && rm -f \"$i\" && "
           "mke2fs -q -t ext2 -b %u %s -d \"$i.tree\" \"$i\" %s 2>/dev/null && "
           "rm -r \"$i.tree\"",
           image_path, prepare, block_size, options, size);
  assert(system(command) == 0);
  load_image();
  assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS);
  assert(ext2_enable_writing(&fs) == FSD_SUCCESS);
  memset(nodes, 0, sizeof(nodes));
  nodes[0] = (struct node){
      .used = true, .is_dir = true, .number = EXT2_ROOT_INODE};
}

static void test_random(unsigned rounds, unsigned crash_every) {
  size_t states = 0;
  size_t created = 0;
  size_t removed = 0;
  // Blocks of directories are not given back, so the root starts large.
  uint32_t free_blocks = 0;
  uint32_t free_inodes = 0;
  for (unsigned round = 0; round < rounds; ++round) {
    bool grow = round / 300 % 2 == 0;
    bool log = round % crash_every == 0;
    struct node before[1];
    size_t changed;
    if (rand() % 3 == 0) {
      states += rename_one(log);
    }
    logging = log;
    if (rand() % 10 < (grow ? 8 : 2)) {
      changed = create_one();
      created += changed != 0;
      logging = false;
      check_crashes(changed, 0, 0);
      states += change_count;
      clear_log();
      if (changed != 0 && !nodes[changed].is_dir) {
        fill(changed);
      }
    } else {
      changed = remove_one();
      removed += changed != 0;
      logging = false;
      before[0] = nodes[changed];
      check_crashes(changed, 0, 0);
      states += change_count;
      clear_log();
      if (changed != 0) {
        assert(memcmp(before, &nodes[changed], sizeof(before)) == 0);
        nodes[changed].used = false;
      }
    }
    if (rand() % 6 == 0) {
      close_orphan();
    }
    if (round % 8 == 0) {
      compare();
    }
    if (round % 128 == 0) {
      sync_and_check();
    }
  }
  for (int pass = 0; pass < 2; ++pass) {
    for (bool any = true; any;) {
      any = false;
      for (size_t i = 1; i < NODES; ++i) {
        if (nodes[i].used && !has_children(i)) {
          uint32_t number;
          bool orphan;
          assert(ext2_unlink(&fs, nodes[nodes[i].parent].number, nodes[i].name,
                             nodes[i].is_dir, &number, &orphan) == FSD_SUCCESS);
          assert(ext2_free_inode(&fs, number) == FSD_SUCCESS);
          nodes[i].used = false;
          any = true;
        }
      }
    }
    sync_and_check();
    if (pass == 0) {
      free_blocks = fs.free_blocks;
      free_inodes = fs.free_inodes;
      for (int i = 0; i < 25; ++i) {
        size_t node = create_one();
        if (node != 0 && !nodes[node].is_dir) {
          fill(node);
        }
      }
    }
  }
  // Nothing is lost, other than what the root may have grown by.
  assert(fs.free_inodes == free_inodes);
  assert(fs.free_blocks <= free_blocks && free_blocks - fs.free_blocks < 12);
  printf("%u: created %zu, removed %zu, renamed %zu and replaced %zu, stopped at "
         "%zu points, with help for %zu%s%s\n",
         fs.block_size, created, removed, renames, replacements, states, helps,
         blocks_full ? ", without blocks at times" : "",
         inodes_full ? ", without inodes at times" : "");
}

// Hard links, symlinks, and directories with an index, made by others.
static void test_others(unsigned block_size) {
  load(block_size, "4M", "-N 1200",
       "echo data > a && ln a b && ln -s a short && "
       "ln -s $(printf '%0200d' 1) long && mkdir many && cd many && "
       "for i in $(seq 700); do : > file-with-a-longer-name-$i; done");
  uint32_t number;
  uint32_t again;
  bool orphan;
  struct ext2_inode inode;
  assert(lookup(EXT2_ROOT_INODE, "a", &number) == FSD_SUCCESS);
  assert(ext2_unlink(&fs, EXT2_ROOT_INODE, "a", false, &again, &orphan) ==
         FSD_SUCCESS);
  assert(again == number && !orphan);
  assert(ext2_get_inode(&fs, number, &inode) == FSD_SUCCESS &&
         inode.links == 1 && inode.size == 5);
  // Renaming between two names of a file does nothing, and replacing one of them does
  // not remove the file.
  assert(ext2_rename(&fs, EXT2_ROOT_INODE, "b", EXT2_ROOT_INODE, "b", &again,
                     &orphan) == FSD_SUCCESS && !orphan);
  assert(ext2_free_inode(&fs, number) == FSD_ERR_CORRUPT && !fs.writable);
  fs.writable = true;
  check_image(false);
  static const char* const names[] = {"b", "short", "long"};
  uint32_t free_blocks = fs.free_blocks;
  for (size_t i = 0; i < 3; ++i) {
    assert(ext2_unlink(&fs, EXT2_ROOT_INODE, names[i], false, &number,
                       &orphan) == FSD_SUCCESS && orphan);
    assert(ext2_free_inode(&fs, number) == FSD_SUCCESS);
  }
  assert(fs.free_blocks == free_blocks + 2);  // The short one has none.
  sync_and_check();

  // Let e2fsck add the index.
  char command[5000];
  int length = snprintf(command, sizeof(command),
                        "e2fsck -fyD '%s' >/dev/null 2>&1", image_path);
  assert(length > 0);
  int status = system(command);
  assert(status != -1);
  load_image();
  assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS &&
         ext2_enable_writing(&fs) == FSD_SUCCESS);
  snprintf(command, sizeof(command),
           "debugfs -R 'stat many' '%s' 2>/dev/null | grep -q 'Flags: 0x1000'",
           image_path);
  assert(system(command) == 0);
  uint32_t many;
  assert(lookup(EXT2_ROOT_INODE, "many", &many) == FSD_SUCCESS);
  logging = true;
  assert(ext2_create(&fs, many, "new", FSD_NODE_FILE, &number) == FSD_SUCCESS);
  assert(ext2_unlink(&fs, many, "file-with-a-longer-name-350", false, &number,
                     &orphan) == FSD_SUCCESS && orphan);
  assert(ext2_free_inode(&fs, number) == FSD_SUCCESS);
  logging = false;
  uint8_t* last = malloc(disk_size);
  assert(last != NULL);
  memcpy(last, disk, disk_size);
  size_t points = change_count;
  for (size_t i = change_count; i-- != 0;) {
    memcpy(disk + changes[i].offset, changes[i].before, changes[i].length);
    uint8_t* state = malloc(disk_size);
    assert(state != NULL);
    memcpy(state, disk, disk_size);
    repair_image(false);
    memcpy(disk, state, disk_size);
    free(state);
  }
  memcpy(disk, last, disk_size);
  free(last);
  clear_log();
  sync_and_check();  // The index would no longer match.

  // Remove files while listing them, a few at a time.
  size_t count;
  size_t total = 0;
  uint64_t cookie = 0;
  do {
    struct fsd_dirent entries[3];
    assert(ext2_get_inode(&fs, many, &inode) == FSD_SUCCESS);
    assert(ext2_list(&fs, &inode, &cookie, entries, 3, &count) == FSD_SUCCESS);
    for (size_t i = 0; i < count; ++i, ++total) {
      assert(ext2_unlink(&fs, many, entries[i].name, false, &number, &orphan) ==
                 FSD_SUCCESS &&
             ext2_free_inode(&fs, number) == FSD_SUCCESS);
    }
  } while (count != 0);
  assert(total == 700);
  assert(ext2_unlink(&fs, EXT2_ROOT_INODE, "many", true, &number, &orphan) ==
             FSD_SUCCESS &&
         ext2_free_inode(&fs, number) == FSD_SUCCESS);
  sync_and_check();
  printf("%u: links and an index, stopped at %zu points\n", block_size, points);
}

static void test_rules(void) {
  uint32_t number;
  bool orphan;
  char name[300];
  memset(name, 'n', sizeof(name));
  name[256] = '\0';
  assert(ext2_create(&fs, EXT2_ROOT_INODE, name, FSD_NODE_FILE, &number) ==
         FSD_ERR_NAME_TOO_LONG);
  name[255] = '\0';
  assert(ext2_create(&fs, EXT2_ROOT_INODE, name, FSD_NODE_FILE, &number) ==
         FSD_SUCCESS);
  struct ext2_inode inode;
  assert(ext2_get_inode(&fs, number, &inode) == FSD_SUCCESS);
  assert(inode.type == FSD_NODE_FILE && inode.permissions == 0644 &&
         inode.size == 0 && inode.links == 1);
  assert(inode.modified / 1000000000 == (int64_t)(DATE / 1000000000));
  uint32_t other;
  assert(ext2_create(&fs, number, "x", FSD_NODE_FILE, &other) ==
         FSD_ERR_NOT_DIR);
  assert(ext2_create(&fs, EXT2_ROOT_INODE, "x", FSD_NODE_SYMLINK, &other) ==
         FSD_ERR_INVALID_ARG);
  assert(ext2_create(&fs, EXT2_ROOT_INODE, "", FSD_NODE_FILE, &other) ==
         FSD_ERR_INVALID_ARG);
  assert(ext2_unlink(&fs, EXT2_ROOT_INODE, "x", false, &other, &orphan) ==
         FSD_ERR_NOT_FOUND);
  assert(ext2_unlink(&fs, EXT2_ROOT_INODE, name, false, &other, &orphan) ==
             FSD_SUCCESS &&
         ext2_free_inode(&fs, number) == FSD_SUCCESS);
  // Without a clock, e2fsck still sees that it was removed.
  date = 0;
  assert(ext2_create(&fs, EXT2_ROOT_INODE, "d", FSD_NODE_DIR, &number) ==
             FSD_SUCCESS &&
         ext2_unlink(&fs, EXT2_ROOT_INODE, "d", true, &number, &orphan) ==
             FSD_SUCCESS &&
         ext2_free_inode(&fs, number) == FSD_SUCCESS);
  sync_and_check();
  date = DATE;
  struct ext2 read_only = fs;
  read_only.writable = false;
  assert(ext2_create(&read_only, EXT2_ROOT_INODE, "x", FSD_NODE_FILE, &other) ==
             FSD_ERR_READ_ONLY &&
         ext2_unlink(&read_only, EXT2_ROOT_INODE, "x", false, &other,
                     &orphan) == FSD_ERR_READ_ONLY &&
         ext2_free_inode(&read_only, 12) == FSD_ERR_READ_ONLY);
}

// The disk fails after any number of writes. Nothing is written after that.
static void test_failures(void) {
  uint8_t* original = malloc(disk_size);
  assert(original != NULL);
  memcpy(original, disk, disk_size);
  size_t total = 0;
  for (size_t allowed = 0;; ++allowed) {
    memcpy(disk, original, disk_size);
    assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS &&
           ext2_enable_writing(&fs) == FSD_SUCCESS);
    uint32_t directory;
    uint32_t file;
    bool orphan;
    writes_left = allowed;
    int err =
        ext2_create(&fs, EXT2_ROOT_INODE, "d", FSD_NODE_DIR, &directory);
    if (err == FSD_SUCCESS) {
      err = ext2_create(&fs, directory, "f", FSD_NODE_FILE, &file);
    }
    if (err == FSD_SUCCESS) {
      err = ext2_rename(&fs, directory, "f", EXT2_ROOT_INODE, "g", &file,
                        &orphan);
    }
    if (err == FSD_SUCCESS) {
      err = ext2_rename(&fs, EXT2_ROOT_INODE, "g", directory, "f", &file,
                        &orphan);
    }
    if (err == FSD_SUCCESS) {
      err = ext2_unlink(&fs, directory, "f", false, &file, &orphan);
    }
    if (err == FSD_SUCCESS) {
      err = ext2_free_inode(&fs, file);
    }
    if (err == FSD_SUCCESS) {
      err = ext2_unlink(&fs, EXT2_ROOT_INODE, "d", true, &directory, &orphan);
    }
    if (err == FSD_SUCCESS) {
      err = ext2_free_inode(&fs, directory);
    }
    writes_left = SIZE_MAX;
    if (err == FSD_SUCCESS) {
      break;
    }
    ++total;
    assert(err == FSD_ERR_IO && !fs.writable);
    assert(ext2_create(&fs, EXT2_ROOT_INODE, "e", FSD_NODE_FILE, &file) ==
           FSD_ERR_READ_ONLY);
    repair_image(false);
  }
  memcpy(disk, original, disk_size);
  free(original);
  assert(ext2_mount(&fs, disk_size) == FSD_SUCCESS &&
         ext2_enable_writing(&fs) == FSD_SUCCESS);
  printf("%u: the disk failed at %zu points\n", fs.block_size, total);
}

// Change images with random damage, which must only do no harm to ext2d.
static void test_damage(unsigned rounds) {
  uint8_t* original = malloc(disk_size);
  static size_t used_blocks[1 << 16];
  size_t used = 0;
  size_t mounted = 0;
  size_t stopped = 0;
  size_t worked = 0;
  assert(original != NULL);
  memcpy(original, disk, disk_size);
  for (size_t i = 0; i < disk_size; i += 1024) {
    for (size_t j = 0; j < 1024; ++j) {
      if (disk[i + j] != 0) {
        used_blocks[used++] = i;
        break;
      }
    }
  }
  for (unsigned round = 0; round < rounds; ++round) {
    memcpy(disk, original, disk_size);
    for (int i = rand() % 48; i >= 0; --i) {
      size_t offset =
          used_blocks[pick(used < 90 || i % 4 == 0 ? used : 90)] + pick(256) * 4;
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
      const struct node* node = &nodes[pick(NODES)];
      const struct node* parent = &nodes[pick_node(true)];
      char name[256];
      uint32_t number;
      bool orphan;
      if (node->used && node != nodes && rand() % 3 == 0) {
        const struct node* target = &nodes[pick(NODES)];
        pick_name(name);
        worked += ext2_rename(&damaged, nodes[node->parent].number, node->name,
                              target->used ? nodes[target->parent].number
                                           : parent->number,
                              target->used && target != nodes ? target->name
                                                              : name,
                              &number, &orphan) == FSD_SUCCESS;
      } else if (rand() % 2) {
        pick_name(name);
        worked += ext2_create(&damaged, parent->number, name,
                              rand() % 2 ? FSD_NODE_DIR : FSD_NODE_FILE,
                              &number) == FSD_SUCCESS;
      } else if (node->used && node != nodes &&
                 ext2_unlink(&damaged, nodes[node->parent].number, node->name,
                             node->is_dir, &number, &orphan) == FSD_SUCCESS &&
                 orphan) {
        worked += ext2_free_inode(&damaged, number) == FSD_SUCCESS;
      }
    }
    ext2_sync(&damaged);
    stopped += !damaged.writable;
  }
  memcpy(disk, original, disk_size);
  free(original);
  assert(mounted > rounds / 20 && stopped != 0 && worked != 0);
  printf("%u: changed %zu damaged images, and stopped for %zu\n", fs.block_size,
         mounted, stopped);
}

int main(int argc, char** argv) {
  assert(argc >= 3);
  unsigned block_size = (unsigned)atoi(argv[2]);
  unsigned seed = argc > 3 ? (unsigned)atoi(argv[3]) : 1;
  srand(seed);
  setvbuf(stdout, NULL, _IOLBF, 0);
  snprintf(image_path, sizeof(image_path), "%s/names-%u-%u.img", argv[1],
           block_size, seed);
  test_others(block_size);
  // The 1k images have groups of only 1 MiB. Here there are not enough inodes.
  load(block_size, "1536K",
       block_size == 1024 ? "-g 1024 -N 128" : "-N 96 -I 128", ":");
  test_rules();
  test_failures();
  test_random(2000, 8);
  assert(inodes_full);
  // And here not enough blocks.
  load(block_size, block_size == 1024 ? "1000K" : "800K",
       block_size == 1024 ? "-g 1024 -N 256" : "-N 256 -I 128", ":");
  blocks_full = false;
  test_random(2000, 8);
  assert(blocks_full);
  for (int i = 0; i < 60; ++i) {
    size_t node = create_one();
    if (node != 0 && !nodes[node].is_dir) {
      fill(node);
    }
  }
  sync_and_check();
  test_damage(3000);
  unlink(image_path);
  printf("%u: names passed, with %zu runs of e2fsck\n", block_size, checks);
  return 0;
}
