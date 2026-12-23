#include "ext2.h"

#include <string.h>
#include "cache.h"

// Structures on the disk are little-endian.
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "big-endian machines need conversions");

#define SUPERBLOCK_OFFSET 1024
#define MAGIC 0xef53
#define STATE_CLEAN 0x1
#define FEATURE_INCOMPAT_FILETYPE 0x2
#define MIN_INODE_SIZE 128
#define MAX_BLOCK_SIZE 4096
#define DIRECT_COUNT 12

// Only the part which is used.
struct superblock {
  uint32_t inode_count;
  uint32_t block_count;
  uint32_t unused1[3];
  uint32_t first_block;
  uint32_t log_block_size;
  uint32_t unused2;
  uint32_t blocks_per_group;
  uint32_t unused3;
  uint32_t inodes_per_group;
  uint32_t unused4[3];
  uint16_t magic;
  uint16_t state;
  uint32_t unused5[4];
  uint32_t revision;
  uint32_t unused6[2];
  uint16_t inode_size;
  uint16_t unused7;
  uint32_t features_compat;
  uint32_t features_incompat;
  uint32_t features_read_only;
};

_Static_assert(offsetof(struct superblock, magic) == 56 &&
                   offsetof(struct superblock, features_read_only) == 100,
               "matches the disk");

struct group {
  uint32_t block_bitmap;
  uint32_t inode_bitmap;
  uint32_t inode_table;
  uint32_t unused[5];
};

_Static_assert(sizeof(struct group) == 32, "matches the disk");

struct disk_inode {
  uint16_t mode;
  uint16_t uid;
  uint32_t size;
  uint32_t unused1[8];
  uint32_t pointers[EXT2_POINTER_COUNT];
  uint32_t unused2[2];
  uint32_t size_high;  // For files. Directories use it for something else.
  uint32_t unused3[4];
};

_Static_assert(offsetof(struct disk_inode, pointers) == 40 &&
                   sizeof(struct disk_inode) == MIN_INODE_SIZE,
               "matches the disk");

struct entry_header {
  uint32_t inode;  // Zero if unused.
  uint16_t length;
  uint8_t name_length;
  uint8_t type;
};

_Static_assert(sizeof(struct entry_header) == 8, "matches the disk");

struct entry {
  struct entry_header header;
  const char* name;  // Not null-terminated.
};

// Blocks before the first one and after the last one are never valid.
static bool block_valid(const struct ext2* fs, uint64_t block) {
  return block >= fs->first_block && block < fs->block_count;
}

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
      .inodes_per_group = super.inodes_per_group,
      .inode_size = has_features ? super.inode_size : MIN_INODE_SIZE,
      .has_types = has_features &&
                   (super.features_incompat & FEATURE_INCOMPAT_FILETYPE) != 0,
      .clean = (super.state & STATE_CLEAN) != 0,
  };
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

int ext2_get_inode(const struct ext2* fs, uint32_t number,
                   struct ext2_inode* inode) {
  if (number == 0 || number > fs->inode_count) {
    return FSD_ERR_CORRUPT;
  }
  uint32_t index = (number - 1) % fs->inodes_per_group;

  // The table of groups follows the block with the superblock.
  uint64_t group_offset =
      ((uint64_t)fs->first_block + 1) * fs->block_size +
      (uint64_t)((number - 1) / fs->inodes_per_group) * sizeof(struct group);
  if (!block_valid(fs, group_offset / fs->block_size)) {
    return FSD_ERR_CORRUPT;
  }
  struct group group;
  int err = cache_read(group_offset, &group, sizeof(group));
  if (err != FSD_SUCCESS) {
    return err;
  }

  uint64_t inode_offset = (uint64_t)index * fs->inode_size;
  if (!block_valid(fs, group.inode_table) ||
      !block_valid(fs, group.inode_table + inode_offset / fs->block_size)) {
    return FSD_ERR_CORRUPT;
  }
  struct disk_inode disk_inode;
  err = cache_read((uint64_t)group.inode_table * fs->block_size + inode_offset,
                   &disk_inode, sizeof(disk_inode));
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (disk_inode.mode == 0) {
    return FSD_ERR_CORRUPT;  // Something refers to an unused one.
  }

  inode->type = node_type(disk_inode.mode);
  inode->permissions = disk_inode.mode & 07777;
  inode->size = disk_inode.size;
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

// Find a block of a file on the disk. It is zero for a hole, which was never
// written to.
static int map_block(const struct ext2* fs, const struct ext2_inode* inode,
                     uint64_t index, uint32_t* block) {
  if (index < DIRECT_COUNT) {
    *block = inode->pointers[index];
    return *block == 0 || block_valid(fs, *block) ? FSD_SUCCESS
                                                  : FSD_ERR_CORRUPT;
  }
  index -= DIRECT_COUNT;

  // The last three pointers lead to trees of one, two and three levels.
  uint32_t fanout = fs->block_size / sizeof(uint32_t);
  uint64_t span = fanout;
  uint32_t levels = 1;
  while (index >= span) {
    index -= span;
    span *= fanout;
    if (++levels > 3) {
      return FSD_ERR_CORRUPT;
    }
  }
  *block = inode->pointers[DIRECT_COUNT + levels - 1];
  for (;;) {
    if (*block == 0) {
      return FSD_SUCCESS;
    }
    if (!block_valid(fs, *block)) {
      return FSD_ERR_CORRUPT;
    }
    if (levels-- == 0) {
      return FSD_SUCCESS;
    }
    span /= fanout;
    int err = cache_read((uint64_t)*block * fs->block_size +
                             index / span * sizeof(uint32_t),
                         block, sizeof(*block));
    if (err != FSD_SUCCESS) {
      return err;
    }
    index %= span;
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

static int load_directory_block(const struct ext2* fs,
                                const struct ext2_inode* directory,
                                uint64_t index) {
  uint32_t block;
  int err = map_block(fs, directory, index, &block);
  if (err != FSD_SUCCESS) {
    return err;
  }
  return block == 0 ? FSD_ERR_CORRUPT
                    : cache_read((uint64_t)block * fs->block_size,
                                 directory_block, fs->block_size);
}

// Get the entry at an offset in the loaded block. Entries never cross blocks.
static int get_entry(const struct ext2* fs, uint32_t offset,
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
    int err = load_directory_block(fs, directory, i);
    if (err != FSD_SUCCESS) {
      return err;
    }
    struct entry entry;
    for (uint32_t offset = 0; offset < fs->block_size;
         offset += entry.header.length) {
      err = get_entry(fs, offset, &entry);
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
      case 1:
        *type = FSD_NODE_FILE;
        break;
      case 2:
        *type = FSD_NODE_DIR;
        break;
      case 7:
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

static bool is_dot(const struct entry* entry) {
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
    int err = load_directory_block(fs, directory, index);
    if (err != FSD_SUCCESS) {
      return err;
    }
    struct entry entry;
    for (uint32_t offset = 0; offset < fs->block_size && *count < max_entries;
         offset += entry.header.length) {
      err = get_entry(fs, offset, &entry);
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
      if (entry.header.inode == 0 || is_dot(&entry)) {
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
