#include <string.h>
#include <fsd/cache.h>
#include "date.h"
#include "ext2.h"
#include "layout.h"
#include "write.h"

#define SECTOR_SIZE 512
#define MAX_FANOUT (MAX_BLOCK_SIZE / sizeof(uint32_t))
// Keeps the number of sectors in range.
#define MAX_FILE_SIZE (1ULL << 40)

// The group whose blocks were allocated or freed last. Changes are made here first,
// and reach the disk in commit_group.
static struct {
  bool loaded;
  bool changed;
  uint32_t number;
  struct group group;
  uint8_t bitmap[MAX_BLOCK_SIZE];
} current;

static const uint8_t zeros[MAX_BLOCK_SIZE];

static uint64_t block_offset(const struct ext2* fs, uint32_t block) {
  return (uint64_t)block * fs->block_size;
}

static int write_superblock(size_t offset, const void* data, size_t length) {
  return cache_write(SUPERBLOCK_OFFSET + offset, data, length);
}

static int write_state(struct ext2* fs, uint16_t state) {
  int err =
      write_superblock(offsetof(struct superblock, state), &state, sizeof(state));
  if (err == FSD_SUCCESS) {
    fs->state = state;
    err = cache_flush();
  }
  return err;
}

int ext2_enable_writing(struct ext2* fs) {
  struct superblock super;
  current.loaded = false;
  int err = cache_read(SUPERBLOCK_OFFSET, &super, sizeof(super));
  if (err != FSD_SUCCESS) {
    return err;
  }
  uint32_t features = super.revision != 0 ? super.features_read_only : 0;
  if ((features & ~(uint32_t)(FEATURE_SPARSE_SUPER | FEATURE_LARGE_FILE)) !=
      0) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  if (!fs->clean) {
    return FSD_ERR_READ_ONLY;
  }
  // Each bitmap is one block.
  if (fs->blocks_per_group > fs->block_size * 8 ||
      fs->inodes_per_group > fs->block_size * 8) {
    return FSD_ERR_CORRUPT;
  }
  fs->large_files = (features & FEATURE_LARGE_FILE) != 0;
  fs->state = super.state;
  fs->free_blocks = super.free_blocks;
  fs->free_inodes = super.free_inodes;
  fs->orphans = 0;
  fs->changed = false;
  fs->writable = true;
  return FSD_SUCCESS;
}

int change_begin(struct ext2* fs) {
  if (!fs->writable) {
    return FSD_ERR_READ_ONLY;
  }
  if (fs->changed) {
    return FSD_SUCCESS;
  }
  fs->changed = true;
  return write_state(fs, fs->state & ~STATE_CLEAN);
}

int change_finish(struct ext2* fs, int err) {
  if (err == FSD_ERR_IO || err == FSD_ERR_CORRUPT) {
    fs->writable = false;
    current.loaded = false;
  }
  return err;
}

int ext2_sync(struct ext2* fs) {
  if (!fs->writable || !fs->changed) {
    return FSD_SUCCESS;
  }
  if (fs->orphans != 0) {
    return change_finish(fs, cache_flush());
  }
  int err = write_superblock(offsetof(struct superblock, free_blocks),
                             &fs->free_blocks, sizeof(fs->free_blocks));
  if (err == FSD_SUCCESS) {
    err = write_superblock(offsetof(struct superblock, free_inodes),
                           &fs->free_inodes, sizeof(fs->free_inodes));
  }
  uint64_t now = date_now();
  if (err == FSD_SUCCESS && now != 0) {
    uint32_t seconds = (uint32_t)(now / 1000000000);
    err = write_superblock(offsetof(struct superblock, write_time), &seconds,
                           sizeof(seconds));
  }
  // It is only clean once everything else is certain to be on the disk.
  if (err == FSD_SUCCESS) {
    err = cache_flush();
  }
  if (err == FSD_SUCCESS) {
    err = write_state(fs, fs->state | STATE_CLEAN);
  }
  if (err == FSD_SUCCESS) {
    fs->changed = false;
  }
  return change_finish(fs, err);
}

static uint32_t group_of(const struct ext2* fs, uint32_t block) {
  return (block - fs->first_block) / fs->blocks_per_group;
}

static uint32_t group_start(const struct ext2* fs, uint32_t number) {
  return fs->first_block + number * fs->blocks_per_group;
}

// Check a block which a file uses, or is about to. A damaged filesystem must not
// cause its own structures to be overwritten.
static int check_block(const struct ext2* fs, uint32_t block) {
  if (!block_valid(fs, block)) {
    return FSD_ERR_CORRUPT;
  }
  uint32_t number = group_of(fs, block);
  struct group group;
  if (current.loaded && current.number == number) {
    group = current.group;
  } else {
    int err = ext2_read_group(fs, number, &group);
    if (err != FSD_SUCCESS) {
      return err;
    }
  }
  uint32_t table_blocks =
      (uint32_t)(((uint64_t)fs->inodes_per_group * fs->inode_size +
                  fs->block_size - 1) /
                 fs->block_size);
  uint64_t groups_end =
      fs->first_block + 1 +
      ((uint64_t)fs->group_count * sizeof(struct group) + fs->block_size - 1) /
          fs->block_size;
  if (block < groups_end || block == group.block_bitmap ||
      block == group.inode_bitmap ||
      (block >= group.inode_table && block - group.inode_table < table_blocks)) {
    return FSD_ERR_CORRUPT;
  }
  return FSD_SUCCESS;
}

static int commit_group(const struct ext2* fs) {
  if (!current.loaded || !current.changed) {
    return FSD_SUCCESS;
  }
  current.changed = false;
  int err = cache_write(block_offset(fs, current.group.block_bitmap),
                        current.bitmap, fs->block_size);
  if (err != FSD_SUCCESS) {
    return err;
  }
  uint64_t table = ((uint64_t)fs->first_block + 1) * fs->block_size;
  return cache_write(table + (uint64_t)current.number * sizeof(struct group) +
                         offsetof(struct group, free_blocks),
                     &current.group.free_blocks,
                     sizeof(current.group.free_blocks));
}

static int load_group(const struct ext2* fs, uint32_t number) {
  if (current.loaded && current.number == number) {
    return FSD_SUCCESS;
  }
  int err = commit_group(fs);
  current.loaded = false;
  if (err == FSD_SUCCESS) {
    err = ext2_read_group(fs, number, &current.group);
  }
  if (err == FSD_SUCCESS && !block_valid(fs, current.group.block_bitmap)) {
    err = FSD_ERR_CORRUPT;
  }
  if (err == FSD_SUCCESS) {
    err = cache_read(block_offset(fs, current.group.block_bitmap),
                     current.bitmap, fs->block_size);
  }
  if (err == FSD_SUCCESS) {
    current.loaded = true;
    current.changed = false;
    current.number = number;
  }
  return err;
}

// Find a free block of the current group at or after a position in it.
static bool find_free(const struct ext2* fs, uint32_t from, uint32_t* found) {
  uint32_t count = fs->block_count - group_start(fs, current.number);
  if (count > fs->blocks_per_group) {
    count = fs->blocks_per_group;
  }
  for (uint32_t i = from; i < count; ++i) {
    if (i % 8 == 0 && current.bitmap[i / 8] == 0xff) {
      i += 7;
    } else if ((current.bitmap[i / 8] & (1u << (i % 8))) == 0) {
      *found = i;
      return true;
    }
  }
  return false;
}

// Mark a block as used on the disk, so that nothing else gets it. It is as close
// after the goal as possible.
static int allocate_block(struct ext2* fs, uint32_t goal, uint32_t* block) {
  if (!block_valid(fs, goal)) {
    goal = fs->first_block;
  }
  uint32_t first = group_of(fs, goal);
  uint32_t from = (goal - fs->first_block) % fs->blocks_per_group;
  // The first group comes again at the end, for the part before the goal.
  for (uint32_t i = 0; i <= fs->group_count; ++i) {
    uint32_t number = (uint32_t)(((uint64_t)first + i) % fs->group_count);
    int err = FSD_SUCCESS;
    struct group group = current.group;
    if (!current.loaded || current.number != number) {
      err = ext2_read_group(fs, number, &group);
    }
    if (err == FSD_SUCCESS && group.free_blocks == 0) {
      continue;
    }
    if (err == FSD_SUCCESS) {
      err = load_group(fs, number);
    }
    if (err != FSD_SUCCESS) {
      return err;
    }
    uint32_t index;
    if (!find_free(fs, i == 0 ? from : 0, &index)) {
      continue;
    }
    *block = group_start(fs, number) + index;
    err = check_block(fs, *block);
    if (err != FSD_SUCCESS) {
      return err;
    }
    current.bitmap[index / 8] |= (uint8_t)(1u << (index % 8));
    --current.group.free_blocks;
    current.changed = true;
    if (fs->free_blocks != 0) {
      --fs->free_blocks;
    }
    return commit_group(fs);
  }
  return FSD_ERR_NO_SPACE;
}

// Mark a block as unused, which nothing on the disk may refer to any more. This is
// only on the disk after commit_group.
static int free_block(struct ext2* fs, uint32_t block) {
  int err = check_block(fs, block);
  if (err == FSD_SUCCESS) {
    err = load_group(fs, group_of(fs, block));
  }
  if (err != FSD_SUCCESS) {
    return err;
  }
  uint32_t index = (block - fs->first_block) % fs->blocks_per_group;
  uint8_t bit = (uint8_t)(1u << (index % 8));
  // This also ends any loop in a damaged file.
  if ((current.bitmap[index / 8] & bit) == 0 ||
      current.group.free_blocks == UINT16_MAX) {
    return FSD_ERR_CORRUPT;
  }
  current.bitmap[index / 8] &= (uint8_t)~bit;
  ++current.group.free_blocks;
  current.changed = true;
  ++fs->free_blocks;
  return FSD_SUCCESS;
}

uint64_t file_size(const struct file* file) {
  return (uint64_t)file->inode.size_high << 32 | file->inode.size;
}

void file_set_size(struct file* file, uint64_t size) {
  file->inode.size = (uint32_t)size;
  file->inode.size_high = (uint32_t)(size >> 32);
  file->changed = true;
}

static uint64_t max_size(const struct ext2* fs) {
  uint64_t fanout = fs->block_size / sizeof(uint32_t);
  uint64_t size =
      (DIRECT_COUNT + fanout + fanout * fanout + fanout * fanout * fanout) *
      fs->block_size;
  uint64_t limit = fs->large_files ? MAX_FILE_SIZE : INT32_MAX;
  return size < limit ? size : limit;
}

int file_load(const struct ext2* fs, uint32_t number, struct file* file) {
  file->changed = false;
  int err = ext2_read_inode(fs, number, &file->inode, &file->position);
  if (err == FSD_SUCCESS &&
      (file->inode.flags & (INODE_IMMUTABLE | INODE_APPEND_ONLY)) != 0) {
    err = FSD_ERR_ACCESS_DENIED;
  }
  return err;
}

static int open_file(const struct ext2* fs, uint32_t number,
                     struct file* file) {
  int err = file_load(fs, number, file);
  if (err == FSD_SUCCESS && (file->inode.mode & MODE_TYPE) != MODE_FILE) {
    err = FSD_ERR_NOT_SUPPORTED;
  }
  return err;
}

static bool has_extra(const struct ext2* fs, const struct disk_inode* inode) {
  return fs->inode_size >= sizeof(*inode) &&
         inode->extra_size >= sizeof(*inode) - MIN_INODE_SIZE;
}

int file_store_same_time(const struct ext2* fs, struct file* file) {
  file->changed = false;
  return cache_write(
      file->position, &file->inode,
      has_extra(fs, &file->inode) ? sizeof(file->inode) : MIN_INODE_SIZE);
}

int file_store(const struct ext2* fs, struct file* file) {
  struct disk_inode* inode = &file->inode;
  uint64_t now = date_now();
  if (now != 0) {
    uint64_t seconds = now / 1000000000;
    inode->change_time = inode->modify_time = (uint32_t)seconds;
    if (has_extra(fs, inode)) {
      // The lower half is signed, so this is how often it has wrapped around.
      uint32_t extra = (uint32_t)((seconds + 0x80000000) >> 32 & 3) |
                       (uint32_t)(now % 1000000000) << 2;
      inode->change_time_extra = inode->modify_time_extra = extra;
    }
  }
  return file_store_same_time(fs, file);
}

// Follow the pointers to a block of a file for as long as there are any. Gives the
// block and level where they end, which is the wanted block if that is the last level.
// Otherwise the next pointer is zero.
static int follow(const struct ext2* fs, const struct file* file,
                  const struct block_path* path, uint32_t* block,
                  uint32_t* level) {
  uint32_t next = file->inode.pointers[path->index[0]];
  *block = 0;
  *level = 0;
  for (uint32_t i = 0; next != 0; ++i) {
    int err = check_block(fs, next);
    if (err != FSD_SUCCESS) {
      return err;
    }
    *block = next;
    *level = i;
    if (i == path->levels) {
      break;
    }
    err = cache_read(
        block_offset(fs, next) + path->index[i + 1] * sizeof(uint32_t), &next,
        sizeof(next));
    if (err != FSD_SUCCESS) {
      return err;
    }
  }
  return FSD_SUCCESS;
}

// Find a block of a file, which is zero for a hole.
static int find_block(const struct ext2* fs, const struct file* file,
                      uint64_t index, uint32_t* block) {
  struct block_path path;
  uint32_t level;
  int err = ext2_find_path(fs, index, &path);
  if (err == FSD_SUCCESS) {
    err = follow(fs, file, &path, block, &level);
  }
  if (err == FSD_SUCCESS && *block != 0 && level != path.levels) {
    *block = 0;
  }
  return err;
}

// Clear what is after a position in its block.
static int clear_rest(const struct ext2* fs, const struct file* file,
                      uint64_t position) {
  uint32_t start = (uint32_t)(position % fs->block_size);
  if (start == 0) {
    return FSD_SUCCESS;
  }
  uint32_t block;
  int err = find_block(fs, file, position / fs->block_size, &block);
  if (err == FSD_SUCCESS && block != 0) {
    err = cache_write(block_offset(fs, block) + start, zeros,
                      fs->block_size - start);
  }
  return err;
}

// Extend a file with a hole. Whatever was in its last block after the end is not
// necessarily zero.
static int extend(const struct ext2* fs, struct file* file, uint64_t size) {
  int err = clear_rest(fs, file, file_size(file));
  if (err == FSD_SUCCESS) {
    file_set_size(file, size);
  }
  return err;
}

// Add a block to a file where it has a hole, with the given data and zeros around
// that. The last block and level which exist are those from follow.
static int add_block(struct ext2* fs, struct file* file, uint64_t index,
                     const struct block_path* path, uint32_t parent,
                     uint32_t parent_level, uint32_t start, const void* data,
                     size_t count) {
  static _Alignas(uint32_t) uint8_t contents[MAX_BLOCK_SIZE];
  int err = FSD_SUCCESS;
  // Blocks may not be linked after the end.
  if (file->changed) {
    err = file_store(fs, file);
  }

  // Keep files together, or else close to their inode.
  uint32_t goal = 0;
  if (err == FSD_SUCCESS && index != 0) {
    err = find_block(fs, file, index - 1, &goal);
  }
  if (goal != 0) {
    ++goal;
  } else {
    goal = (uint32_t)(file->position / fs->block_size);
  }

  // Start with the data, then add the missing levels above it. Nothing refers to
  // any of this until all of it is on the disk.
  uint32_t missing = parent == 0 ? 0 : parent_level + 1;
  uint32_t added[1 + MAX_LEVELS];
  uint32_t added_count = 0;
  for (uint32_t level = path->levels + 1; err == FSD_SUCCESS && level > missing;
       --level) {
    uint32_t block;
    err = allocate_block(fs, goal, &block);
    if (err != FSD_SUCCESS) {
      break;
    }
    memset(contents, 0, fs->block_size);
    if (added_count == 0) {
      memcpy(contents + start, data, count);
    } else {
      memcpy(contents + path->index[level] * sizeof(uint32_t),
             &added[added_count - 1], sizeof(uint32_t));
    }
    added[added_count++] = block;
    goal = block + 1;
    err = cache_write(block_offset(fs, block), contents, fs->block_size);
  }
  if (err == FSD_ERR_NO_SPACE) {
    for (uint32_t i = 0; i < added_count; ++i) {
      int free_err = free_block(fs, added[i]);
      if (free_err != FSD_SUCCESS) {
        return free_err;
      }
    }
    int commit_err = commit_group(fs);
    return commit_err == FSD_SUCCESS ? err : commit_err;
  }
  if (err != FSD_SUCCESS) {
    return err;
  }

  uint32_t top = added[added_count - 1];
  if (parent == 0) {
    file->inode.pointers[path->index[0]] = top;
  } else {
    err = cache_write(
        block_offset(fs, parent) + path->index[missing] * sizeof(uint32_t),
        &top, sizeof(top));
    if (err != FSD_SUCCESS) {
      return err;
    }
  }
  file->inode.sectors += added_count * (fs->block_size / SECTOR_SIZE);
  uint64_t end = index * fs->block_size + start + count;
  if (end > file_size(file)) {
    file_set_size(file, end);
  }
  return file_store(fs, file);
}

int file_append_block(struct ext2* fs, struct file* file,
                      const void* contents) {
  uint64_t index = file_size(file) / fs->block_size;
  struct block_path path;
  uint32_t block;
  uint32_t level;
  int err = ext2_find_path(fs, index, &path);
  if (err == FSD_SUCCESS) {
    err = follow(fs, file, &path, &block, &level);
  }
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (block != 0 && level == path.levels) {
    return FSD_ERR_CORRUPT;  // There is one after the end already.
  }
  return add_block(fs, file, index, &path, block, level, 0, contents,
                   fs->block_size);
}

static int write_block(struct ext2* fs, struct file* file, uint64_t position,
                       const void* data, size_t count) {
  uint64_t index = position / fs->block_size;
  uint32_t start = (uint32_t)(position % fs->block_size);
  struct block_path path;
  uint32_t block;
  uint32_t level;
  int err = ext2_find_path(fs, index, &path);
  if (err == FSD_SUCCESS) {
    err = follow(fs, file, &path, &block, &level);
  }
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (block == 0 || level != path.levels) {
    return add_block(fs, file, index, &path, block, level, start, data, count);
  }
  err = cache_write(block_offset(fs, block) + start, data, count);
  if (err == FSD_SUCCESS) {
    file->changed = true;  // At least the time.
    if (position + count > file_size(file)) {
      file_set_size(file, position + count);
    }
  }
  return err;
}

int ext2_write(struct ext2* fs, uint32_t number, uint64_t offset,
               const void* data, size_t length, size_t* actual) {
  *actual = 0;
  if (!fs->writable) {
    return FSD_ERR_READ_ONLY;
  }
  struct file file;
  int err = open_file(fs, number, &file);
  if (err != FSD_SUCCESS || length == 0) {
    return change_finish(fs, err);
  }
  uint64_t limit = max_size(fs);
  if (offset >= limit) {
    return FSD_ERR_TOO_LARGE;
  }
  if (length > limit - offset) {
    length = limit - offset;
  }
  uint64_t old_size = file_size(&file);
  err = change_begin(fs);
  if (err == FSD_SUCCESS && offset > old_size) {
    err = extend(fs, &file, offset);
  }
  size_t done = 0;
  while (err == FSD_SUCCESS && done < length) {
    size_t count = fs->block_size - (offset + done) % fs->block_size;
    if (count > length - done) {
      count = length - done;
    }
    err = write_block(fs, &file, offset + done, (const uint8_t*)data + done,
                      count);
    if (err == FSD_SUCCESS) {
      done += count;
    }
  }
  if (err == FSD_ERR_NO_SPACE) {
    if (done != 0) {
      err = FSD_SUCCESS;
    } else if (offset > old_size) {
      file_set_size(&file, old_size);
    }
  }
  if ((err == FSD_SUCCESS || err == FSD_ERR_NO_SPACE) && file.changed) {
    int store_err = file_store(fs, &file);
    err = store_err == FSD_SUCCESS ? err : store_err;
  }
  if (err == FSD_SUCCESS) {
    *actual = done;
  }
  return change_finish(fs, err);
}

// Free a block and, if it has pointers, all blocks below it.
static int free_tree(struct ext2* fs, struct file* file, uint32_t block,
                     uint32_t levels) {
  static uint32_t pointers[MAX_LEVELS][MAX_FANOUT];
  if (block == 0) {
    return FSD_SUCCESS;
  }
  int err = check_block(fs, block);
  if (err == FSD_SUCCESS && levels != 0) {
    uint32_t* children = pointers[levels - 1];
    err = cache_read(block_offset(fs, block), children, fs->block_size);
    for (uint32_t i = 0;
         err == FSD_SUCCESS && i < fs->block_size / sizeof(uint32_t); ++i) {
      err = free_tree(fs, file, children[i], levels - 1);
    }
  }
  if (err == FSD_SUCCESS) {
    err = free_block(fs, block);
  }
  uint32_t sectors = fs->block_size / SECTOR_SIZE;
  if (err == FSD_SUCCESS && file->inode.sectors >= sectors) {
    file->inode.sectors -= sectors;
  }
  return err;
}

// Pointers which were removed from blocks that the file keeps.
static struct {
  uint32_t count;
  uint32_t levels[MAX_LEVELS];  // Below each of the pointers.
  uint32_t pointers[MAX_LEVELS][MAX_FANOUT];
} removed;

// Remove the pointers to all but the first blocks of a tree, of which it keeps at
// least one.
static int trim_tree(const struct ext2* fs, uint32_t block, uint32_t levels,
                     uint64_t keep) {
  uint32_t fanout = fs->block_size / sizeof(uint32_t);
  uint64_t span = 1;
  for (uint32_t i = 1; i < levels; ++i) {
    span *= fanout;
  }
  while (block != 0) {
    uint32_t* pointers = removed.pointers[removed.count];
    int err = check_block(fs, block);
    if (err == FSD_SUCCESS) {
      err = cache_read(block_offset(fs, block), pointers, fs->block_size);
    }
    if (err != FSD_SUCCESS) {
      return err;
    }
    uint32_t first = (uint32_t)((keep + span - 1) / span);
    uint32_t child = keep % span != 0 ? pointers[keep / span] : 0;
    bool any = false;
    for (uint32_t i = 0; i < fanout; ++i) {
      if (i < first) {
        pointers[i] = 0;
      } else if (pointers[i] != 0) {
        any = true;
      }
    }
    if (any) {
      err = cache_write(block_offset(fs, block) + first * sizeof(uint32_t),
                        zeros, (fanout - first) * sizeof(uint32_t));
      if (err != FSD_SUCCESS) {
        return err;
      }
      removed.levels[removed.count++] = --levels;
    } else {
      --levels;
    }
    // Zero at the last level, where the span is one.
    block = child;
    keep %= span;
    span /= fanout;
  }
  return FSD_SUCCESS;
}

int file_shrink(struct ext2* fs, struct file* file, uint64_t size) {
  uint32_t fanout = fs->block_size / sizeof(uint32_t);
  uint64_t keep = (size + fs->block_size - 1) / fs->block_size;
  uint32_t pointers[EXT2_POINTER_COUNT] = {0};
  removed.count = 0;

  // First remove all pointers. The file has holes at its end until the new size is
  // on the disk.
  for (uint32_t i = 0; i < DIRECT_COUNT; ++i) {
    if (i >= keep) {
      pointers[i] = file->inode.pointers[i];
      file->inode.pointers[i] = 0;
    }
  }
  uint64_t start = DIRECT_COUNT;
  uint64_t span = 1;
  for (uint32_t levels = 1; levels <= MAX_LEVELS; ++levels) {
    span *= fanout;
    uint32_t i = DIRECT_COUNT + levels - 1;
    if (keep <= start) {
      pointers[i] = file->inode.pointers[i];
      file->inode.pointers[i] = 0;
    } else if (keep < start + span) {
      int err =
          trim_tree(fs, file->inode.pointers[i], levels, keep - start);
      if (err != FSD_SUCCESS) {
        return err;
      }
    }
    start += span;
  }
  file_set_size(file, size);
  int err = file_store(fs, file);
  if (err == FSD_SUCCESS) {
    err = clear_rest(fs, file, size);
  }

  // Then nothing refers to these blocks.
  for (uint32_t i = 0; err == FSD_SUCCESS && i < EXT2_POINTER_COUNT; ++i) {
    err = free_tree(fs, file, pointers[i],
                    i < DIRECT_COUNT ? 0 : i - DIRECT_COUNT + 1);
  }
  for (uint32_t i = 0; i < removed.count; ++i) {
    for (uint32_t j = 0; err == FSD_SUCCESS && j < fanout; ++j) {
      err = free_tree(fs, file, removed.pointers[i][j], removed.levels[i]);
    }
  }
  return err == FSD_SUCCESS ? commit_group(fs) : err;
}

int ext2_truncate(struct ext2* fs, uint32_t number, uint64_t size) {
  if (!fs->writable) {
    return FSD_ERR_READ_ONLY;
  }
  struct file file;
  int err = open_file(fs, number, &file);
  if (err != FSD_SUCCESS) {
    return change_finish(fs, err);
  }
  if (size > max_size(fs)) {
    return FSD_ERR_TOO_LARGE;
  }
  err = change_begin(fs);
  if (err == FSD_SUCCESS && size > file_size(&file)) {
    err = extend(fs, &file, size);
  } else if (err == FSD_SUCCESS && size < file_size(&file)) {
    err = file_shrink(fs, &file, size);
  }
  if (err == FSD_SUCCESS) {
    err = file_store(fs, &file);
  }
  return change_finish(fs, err);
}
