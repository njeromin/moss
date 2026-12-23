#include "ext2.h"

#include <string.h>
#include <fsd/cache.h>
#include "layout.h"

#define MAGIC 0xef53
#define FEATURE_INCOMPAT_FILETYPE 0x2

int ext2_mount(struct ext2* fs, uint64_t disk_size) {
  struct superblock super;
  if (disk_size < SUPERBLOCK_OFFSET + 1024) {
    return FSD_ERR_NOT_FOUND;
  }
  int err = cache_read(SUPERBLOCK_OFFSET, &super, sizeof(super));
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (super.magic != MAGIC) {
    return FSD_ERR_NOT_FOUND;
  }
  // Compatible features, and those which only matter for writing, are ignored.
  bool has_features = super.revision != 0;
  if (super.revision > 1 || super.log_block_size > 2 ||
      (has_features &&
       (super.features_incompat & ~FEATURE_INCOMPAT_FILETYPE) != 0)) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  *fs = (struct ext2){
      .block_size = 1024u << super.log_block_size,
      .first_block = super.first_block,
      .block_count = super.block_count,
      .inode_count = super.inode_count,
      .blocks_per_group = super.blocks_per_group,
      .inodes_per_group = super.inodes_per_group,
      .inode_size = has_features ? super.inode_size : MIN_INODE_SIZE,
      .first_inode = has_features ? super.first_inode : 11,
      .has_types = has_features &&
                   (super.features_incompat & FEATURE_INCOMPAT_FILETYPE) != 0,
      .clean = (super.state & (STATE_CLEAN | STATE_ERRORS)) == STATE_CLEAN,
  };
  if (has_features) {
    _Static_assert(sizeof(super.uuid) == sizeof(fs->info.uuid) &&
                       sizeof(super.label) < sizeof(fs->info.label),
                   "the rest of the label is zero");
    memcpy(fs->info.uuid, super.uuid, sizeof(super.uuid));
    memcpy(fs->info.label, super.label, sizeof(super.label));
  }
  if (fs->first_block != (fs->block_size == 1024 ? 1 : 0) ||
      fs->block_count <= fs->first_block ||
      fs->block_count > disk_size / fs->block_size ||
      super.blocks_per_group == 0 || fs->inodes_per_group == 0 ||
      fs->inode_size < MIN_INODE_SIZE || fs->inode_size > fs->block_size ||
      (fs->inode_size & (fs->inode_size - 1)) != 0) {
    return FSD_ERR_CORRUPT;
  }
  uint64_t groups = ((uint64_t)fs->block_count - fs->first_block +
                     super.blocks_per_group - 1) /
                    super.blocks_per_group;
  if (fs->inode_count > groups * fs->inodes_per_group) {
    return FSD_ERR_CORRUPT;
  }
  fs->group_count = (uint32_t)groups;

  struct ext2_inode root;
  err = ext2_get_inode(fs, EXT2_ROOT_INODE, &root);
  if (err == FSD_SUCCESS && root.type != FSD_NODE_DIR) {
    err = FSD_ERR_CORRUPT;
  }
  return err;
}

static uint32_t node_type(uint16_t mode) {
  switch (mode >> 12) {
    case 0x4:
      return FSD_NODE_DIR;
    case 0x8:
      return FSD_NODE_FILE;
    case 0xa:
      return FSD_NODE_SYMLINK;
    default:
      return FSD_NODE_OTHER;
  }
}

int ext2_read_group(const struct ext2* fs, uint32_t number,
                    struct group* group) {
  // The table of groups follows the block with the superblock.
  uint64_t offset = ((uint64_t)fs->first_block + 1) * fs->block_size +
                    (uint64_t)number * sizeof(*group);
  return block_valid(fs, offset / fs->block_size)
             ? cache_read(offset, group, sizeof(*group))
             : FSD_ERR_CORRUPT;
}

int ext2_find_inode(const struct ext2* fs, uint32_t number,
                    uint64_t* position) {
  if (number == 0 || number > fs->inode_count) {
    return FSD_ERR_CORRUPT;
  }
  struct group group;
  int err = ext2_read_group(fs, (number - 1) / fs->inodes_per_group, &group);
  if (err != FSD_SUCCESS) {
    return err;
  }
  uint64_t offset =
      (uint64_t)((number - 1) % fs->inodes_per_group) * fs->inode_size;
  if (!block_valid(fs, group.inode_table) ||
      !block_valid(fs, group.inode_table + offset / fs->block_size)) {
    return FSD_ERR_CORRUPT;
  }
  *position = (uint64_t)group.inode_table * fs->block_size + offset;
  return FSD_SUCCESS;
}

int ext2_read_inode(const struct ext2* fs, uint32_t number,
                    struct disk_inode* inode, uint64_t* position) {
  int err = ext2_find_inode(fs, number, position);
  if (err != FSD_SUCCESS) {
    return err;
  }
  memset(inode, 0, sizeof(*inode));
  err = cache_read(
      *position, inode,
      fs->inode_size < sizeof(*inode) ? MIN_INODE_SIZE : sizeof(*inode));
  if (err == FSD_SUCCESS && inode->mode == 0) {
    err = FSD_ERR_CORRUPT;  // Something refers to an unused one.
  }
  return err;
}

static int64_t modify_time(const struct disk_inode* inode) {
  const int64_t second = 1000000000;
  int64_t seconds = (int32_t)inode->modify_time;
  int64_t nanoseconds = 0;
  if (inode->extra_size >= sizeof(*inode) - MIN_INODE_SIZE) {
    seconds += (int64_t)(inode->modify_time_extra & 3) << 32;
    nanoseconds = inode->modify_time_extra >> 2;
  }
  // The disk can have later dates than this.
  return seconds < INT64_MAX / second - 1 ? seconds * second + nanoseconds
                                          : INT64_MAX;
}

int ext2_get_inode(const struct ext2* fs, uint32_t number,
                   struct ext2_inode* inode) {
  struct disk_inode disk_inode;
  uint64_t position;
  int err = ext2_read_inode(fs, number, &disk_inode, &position);
  if (err != FSD_SUCCESS) {
    return err;
  }
  inode->type = node_type(disk_inode.mode);
  inode->permissions = disk_inode.mode & 07777;
  inode->links = disk_inode.links;
  inode->size = disk_inode.size;
  inode->modified = modify_time(&disk_inode);
  memcpy(inode->pointers, disk_inode.pointers, sizeof(inode->pointers));
  if (inode->type == FSD_NODE_FILE) {
    inode->size |= (uint64_t)disk_inode.size_high << 32;
  } else if (inode->type == FSD_NODE_DIR &&
             (inode->size % fs->block_size != 0 ||
              inode->size / fs->block_size > fs->block_count)) {
    return FSD_ERR_CORRUPT;
  }
  return FSD_SUCCESS;
}

int ext2_find_path(const struct ext2* fs, uint64_t block_index,
                   struct block_path* path) {
  if (block_index < DIRECT_COUNT) {
    *path = (struct block_path){.index = {(uint32_t)block_index}};
    return FSD_SUCCESS;
  }
  block_index -= DIRECT_COUNT;

  // The last three pointers lead to trees of one, two and three levels.
  uint32_t fanout = fs->block_size / sizeof(uint32_t);
  uint64_t span = fanout;
  uint32_t levels = 1;
  while (block_index >= span) {
    block_index -= span;
    span *= fanout;
    if (++levels > MAX_LEVELS) {
      return FSD_ERR_CORRUPT;
    }
  }
  path->levels = levels;
  path->index[0] = DIRECT_COUNT + levels - 1;
  for (uint32_t i = levels; i != 0; --i) {
    path->index[i] = block_index % fanout;
    block_index /= fanout;
  }
  return FSD_SUCCESS;
}

// Find a block of a file on the disk. It is zero for a hole, which was never
// written to.
static int map_block(const struct ext2* fs, const struct ext2_inode* inode,
                     uint64_t index, uint32_t* block) {
  struct block_path path;
  int err = ext2_find_path(fs, index, &path);
  if (err != FSD_SUCCESS) {
    return err;
  }
  *block = inode->pointers[path.index[0]];
  for (uint32_t level = 0;; ++level) {
    if (*block == 0) {
      return FSD_SUCCESS;
    }
    if (!block_valid(fs, *block)) {
      return FSD_ERR_CORRUPT;
    }
    if (level == path.levels) {
      return FSD_SUCCESS;
    }
    err = cache_read((uint64_t)*block * fs->block_size +
                         path.index[level + 1] * sizeof(uint32_t),
                     block, sizeof(*block));
    if (err != FSD_SUCCESS) {
      return err;
    }
  }
}

int ext2_read(const struct ext2* fs, const struct ext2_inode* inode,
              uint64_t offset, void* out, size_t length, size_t* actual) {
  *actual = 0;
  if (inode->type != FSD_NODE_FILE && inode->type != FSD_NODE_DIR) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  if (offset >= inode->size) {
    return FSD_SUCCESS;
  }
  if (length > inode->size - offset) {
    length = inode->size - offset;
  }
  uint8_t* bytes = out;
  size_t done = 0;
  while (done < length) {
    uint64_t position = offset + done;
    uint32_t start = position % fs->block_size;
    size_t count = fs->block_size - start;
    if (count > length - done) {
      count = length - done;
    }
    uint32_t block;
    int err = map_block(fs, inode, position / fs->block_size, &block);
    if (err == FSD_SUCCESS && block != 0) {
      err = cache_read((uint64_t)block * fs->block_size + start, bytes + done,
                       count);
    } else if (err == FSD_SUCCESS) {
      memset(bytes + done, 0, count);
    }
    if (err != FSD_SUCCESS) {
      return err;
    }
    done += count;
  }
  *actual = done;
  return FSD_SUCCESS;
}

// The block of a directory which is being searched.
static _Alignas(struct entry_header) uint8_t directory_block[MAX_BLOCK_SIZE];

int ext2_load_entries(const struct ext2* fs, const struct ext2_inode* directory,
                      uint64_t index, uint32_t* block) {
  int err = map_block(fs, directory, index, block);
  if (err != FSD_SUCCESS) {
    return err;
  }
  return *block == 0 ? FSD_ERR_CORRUPT
                     : cache_read((uint64_t)*block * fs->block_size,
                                  directory_block, fs->block_size);
}

int ext2_get_entry(const struct ext2* fs, uint32_t offset,
                   struct entry* entry) {
  uint32_t space = fs->block_size - offset;
  if (space < sizeof(entry->header)) {
    return FSD_ERR_CORRUPT;
  }
  memcpy(&entry->header, directory_block + offset, sizeof(entry->header));
  entry->name = (const char*)directory_block + offset + sizeof(entry->header);
  uint32_t length = entry->header.length;
  if (length < sizeof(entry->header) || length % 4 != 0 || length > space) {
    return FSD_ERR_CORRUPT;
  }
  if (entry->header.inode == 0) {
    return FSD_SUCCESS;
  }
  if (entry->header.name_length == 0 ||
      entry->header.name_length > length - sizeof(entry->header)) {
    return FSD_ERR_CORRUPT;
  }
  for (uint32_t i = 0; i < entry->header.name_length; ++i) {
    if (entry->name[i] == '\0' || entry->name[i] == '/') {
      return FSD_ERR_CORRUPT;
    }
  }
  return FSD_SUCCESS;
}

int ext2_lookup(const struct ext2* fs, const struct ext2_inode* directory,
                const char* name, uint32_t* number) {
  if (directory->type != FSD_NODE_DIR) {
    return FSD_ERR_NOT_DIR;
  }
  size_t name_length = strlen(name);
  uint64_t blocks = directory->size / fs->block_size;
  for (uint64_t i = 0; i < blocks; ++i) {
    uint32_t block;
    int err = ext2_load_entries(fs, directory, i, &block);
    if (err != FSD_SUCCESS) {
      return err;
    }
    struct entry entry;
    for (uint32_t offset = 0; offset < fs->block_size;
         offset += entry.header.length) {
      err = ext2_get_entry(fs, offset, &entry);
      if (err != FSD_SUCCESS) {
        return err;
      }
      if (entry.header.inode != 0 && entry.header.name_length == name_length &&
          memcmp(entry.name, name, name_length) == 0) {
        *number = entry.header.inode;
        return FSD_SUCCESS;
      }
    }
  }
  return FSD_ERR_NOT_FOUND;
}

static int entry_type(const struct ext2* fs, const struct entry* entry,
                      uint32_t* type) {
  if (fs->has_types && entry->header.type != 0) {
    switch (entry->header.type) {
      case ENTRY_FILE:
        *type = FSD_NODE_FILE;
        break;
      case ENTRY_DIRECTORY:
        *type = FSD_NODE_DIR;
        break;
      case ENTRY_SYMLINK:
        *type = FSD_NODE_SYMLINK;
        break;
      default:
        *type = FSD_NODE_OTHER;
        break;
    }
    return FSD_SUCCESS;
  }
  struct ext2_inode inode;
  int err = ext2_get_inode(fs, entry->header.inode, &inode);
  if (err == FSD_SUCCESS) {
    *type = inode.type;
  }
  return err;
}

bool ext2_is_dot(const struct entry* entry) {
  uint32_t length = entry->header.name_length;
  return entry->name[0] == '.' &&
         (length == 1 || (length == 2 && entry->name[1] == '.'));
}

int ext2_list(const struct ext2* fs, const struct ext2_inode* directory,
              uint64_t* cookie, struct fsd_dirent* entries, size_t max_entries,
              size_t* count) {
  *count = 0;
  if (directory->type != FSD_NODE_DIR) {
    return FSD_ERR_NOT_DIR;
  }
  // The cookie is the position of the next entry. It comes from the client, so
  // look for the first entry which is not before it.
  while (*cookie < directory->size && *count < max_entries) {
    uint64_t index = *cookie / fs->block_size;
    uint32_t block;
    int err = ext2_load_entries(fs, directory, index, &block);
    if (err != FSD_SUCCESS) {
      return err;
    }
    struct entry entry;
    for (uint32_t offset = 0; offset < fs->block_size && *count < max_entries;
         offset += entry.header.length) {
      err = ext2_get_entry(fs, offset, &entry);
      if (err != FSD_SUCCESS) {
        return err;
      }
      uint64_t position = index * fs->block_size + offset;
      if (position < *cookie) {
        // Everything before it was skipped, so this may end the block.
        if (position + entry.header.length > *cookie) {
          *cookie = position + entry.header.length;
        }
        continue;
      }
      *cookie = position + entry.header.length;
      if (entry.header.inode == 0 || ext2_is_dot(&entry)) {
        continue;
      }
      struct fsd_dirent* out = &entries[*count];
      memset(out, 0, sizeof(*out));
      out->inode = entry.header.inode;
      out->name_len = entry.header.name_length;
      memcpy(out->name, entry.name, entry.header.name_length);
      err = entry_type(fs, &entry, &out->type);
      if (err != FSD_SUCCESS) {
        return err;
      }
      ++*count;
    }
  }
  return FSD_SUCCESS;
}
