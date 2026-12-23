#include <string.h>
#include <fsd/cache.h>
#include "date.h"
#include "ext2.h"
#include "layout.h"
#include "write.h"

#define MAX_NAME_LENGTH 255
#define MAX_LINKS 32000
#define EXTRA_SIZE 32
// e2fsck takes small times of deletion for something else.
#define UNKNOWN_DELETE_TIME 0x40000000

struct directory {
  struct file file;
  struct ext2_inode inode;  // For ext2_load_entries.
};

// Part of a block of a directory.
struct place {
  uint32_t block;  // Zero if there is none.
  uint32_t offset;
  uint32_t length;
};

struct found {
  struct place entry;
  struct place previous;  // In the same block, or none.
  uint32_t number;
};

static uint64_t place_offset(const struct ext2* fs, const struct place* place) {
  return (uint64_t)place->block * fs->block_size + place->offset;
}

static uint32_t entry_size(size_t name_length) {
  return (uint32_t)(sizeof(struct entry_header) + name_length + 3) / 4 * 4;
}

static int open_directory(const struct ext2* fs, uint32_t number,
                          struct directory* directory) {
  int err = file_load(fs, number, &directory->file);
  if (err == FSD_SUCCESS) {
    err = ext2_get_inode(fs, number, &directory->inode);
  }
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (directory->inode.type != FSD_NODE_DIR) {
    return FSD_ERR_NOT_DIR;
  }
  if (directory->inode.links == 0) {
    return FSD_ERR_NOT_FOUND;  // It has been removed.
  }
  // Something else can be there instead, which is not used by Linux.
  return directory->file.inode.size_high == 0 ? FSD_SUCCESS
                                              : FSD_ERR_NOT_SUPPORTED;
}

// Look for a name, and on the way for room for an entry of the given size. The room is
// either an unused entry, or an entry which is longer than it needs to be.
static int search(const struct ext2* fs, const struct directory* directory,
                  const char* name, uint32_t size, struct found* found,
                  struct place* room) {
  size_t name_length = strlen(name);
  uint64_t blocks = directory->inode.size / fs->block_size;
  room->block = 0;
  for (uint64_t i = 0; i < blocks; ++i) {
    uint32_t block;
    int err = ext2_load_entries(fs, &directory->inode, i, &block);
    if (err != FSD_SUCCESS) {
      return err;
    }
    struct entry entry;
    struct place previous = {0};
    for (uint32_t offset = 0; offset < fs->block_size;
         offset += entry.header.length) {
      err = ext2_get_entry(fs, offset, &entry);
      if (err != FSD_SUCCESS) {
        return err;
      }
      struct place place = {block, offset, entry.header.length};
      bool used = entry.header.inode != 0;
      if (used && entry.header.name_length == name_length &&
          memcmp(entry.name, name, name_length) == 0) {
        *found = (struct found){place, previous, entry.header.inode};
        return FSD_SUCCESS;
      }
      uint32_t needed = used ? entry_size(entry.header.name_length) : 0;
      if (room->block == 0 && place.length >= needed + size) {
        *room = place;
      }
      previous = place;
    }
  }
  return FSD_ERR_NOT_FOUND;
}

static int is_empty(const struct ext2* fs, const struct ext2_inode* directory,
                    bool* empty) {
  *empty = false;
  for (uint64_t i = 0; i < directory->size / fs->block_size; ++i) {
    uint32_t block;
    int err = ext2_load_entries(fs, directory, i, &block);
    struct entry entry;
    for (uint32_t offset = 0; err == FSD_SUCCESS && offset < fs->block_size;
         offset += entry.header.length) {
      err = ext2_get_entry(fs, offset, &entry);
      if (err == FSD_SUCCESS && entry.header.inode != 0 &&
          !ext2_is_dot(&entry)) {
        return FSD_SUCCESS;
      }
    }
    if (err != FSD_SUCCESS) {
      return err;
    }
  }
  *empty = true;
  return FSD_SUCCESS;
}

// Linux can add an index to large directories, in what looks like unused entries. It
// ignores that without this flag.
static int remove_index(const struct ext2* fs, struct directory* directory) {
  if ((directory->file.inode.flags & INODE_INDEXED) == 0) {
    return FSD_SUCCESS;
  }
  directory->file.inode.flags &= ~(uint32_t)INODE_INDEXED;
  return file_store(fs, &directory->file);
}

static void set_entry(uint8_t* out, uint32_t number, uint32_t length,
                      uint8_t type, const char* name) {
  struct entry_header header = {number, (uint16_t)length,
                                (uint8_t)strlen(name), type};
  memcpy(out, &header, sizeof(header));
  memcpy(out + sizeof(header), name, header.name_length);
}

// Add an entry with a single small write at the end, before which it is not visible.
static int add_entry(struct ext2* fs, struct directory* directory,
                     const struct place* room, uint32_t number, uint8_t type,
                     const char* name) {
  static uint8_t contents[MAX_BLOCK_SIZE];
  uint32_t size = entry_size(strlen(name));
  if (room->block == 0) {
    memset(contents, 0, fs->block_size);
    set_entry(contents, number, fs->block_size, type, name);
    return file_append_block(fs, &directory->file, contents);
  }
  struct entry_header header;
  uint64_t position = place_offset(fs, room);
  int err = cache_read(position, &header, sizeof(header));
  if (err != FSD_SUCCESS) {
    return err;
  }
  memset(contents, 0, size);
  if (header.inode == 0) {
    set_entry(contents, 0, room->length, type, name);
    err = cache_write(position, contents, size);
    return err == FSD_SUCCESS ? cache_write(position, &number, sizeof(number))
                              : err;
  }
  // Put it at the end of the other one, and then make that shorter.
  uint16_t kept = (uint16_t)entry_size(header.name_length);
  set_entry(contents, number, room->length - kept, type, name);
  err = cache_write(position + kept, contents, size);
  return err == FSD_SUCCESS
             ? cache_write(position + offsetof(struct entry_header, length),
                           &kept, sizeof(kept))
             : err;
}

static int remove_entry(const struct ext2* fs, const struct found* found) {
  if (found->previous.block == 0) {
    uint32_t unused = 0;
    return cache_write(place_offset(fs, &found->entry), &unused,
                       sizeof(unused));
  }
  uint16_t length =
      (uint16_t)(found->previous.length + found->entry.length);
  return cache_write(place_offset(fs, &found->previous) +
                         offsetof(struct entry_header, length),
                     &length, sizeof(length));
}

// Change whether an inode is used, in the bitmap and then in the counts of its group.
static int mark_inode(struct ext2* fs, uint32_t number, bool used,
                      bool is_directory) {
  uint32_t group_number = (number - 1) / fs->inodes_per_group;
  uint32_t index = (number - 1) % fs->inodes_per_group;
  struct group group;
  int err = ext2_read_group(fs, group_number, &group);
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (!block_valid(fs, group.inode_bitmap)) {
    return FSD_ERR_CORRUPT;
  }
  uint64_t position =
      (uint64_t)group.inode_bitmap * fs->block_size + index / 8;
  uint8_t bits;
  err = cache_read(position, &bits, sizeof(bits));
  if (err != FSD_SUCCESS) {
    return err;
  }
  uint8_t bit = (uint8_t)(1u << (index % 8));
  if (((bits & bit) != 0) == used) {
    return FSD_ERR_CORRUPT;
  }
  bits ^= bit;
  err = cache_write(position, &bits, sizeof(bits));
  if (err != FSD_SUCCESS) {
    return err;
  }
  uint16_t counts[2] = {group.free_inodes, group.directories};
  _Static_assert(offsetof(struct group, directories) ==
                     offsetof(struct group, free_inodes) + sizeof(counts[0]),
                 "written together");
  counts[0] = (uint16_t)(counts[0] + (used ? -1 : 1));
  if (is_directory) {
    counts[1] = (uint16_t)(counts[1] + (used ? 1 : -1));
  }
  fs->free_inodes += used ? UINT32_MAX : 1;
  uint64_t table = ((uint64_t)fs->first_block + 1) * fs->block_size;
  return cache_write(table + (uint64_t)group_number * sizeof(group) +
                         offsetof(struct group, free_inodes),
                     counts, sizeof(counts));
}

// Find an unused inode, if possible in the same group as another one.
static int allocate_inode(struct ext2* fs, uint32_t near, bool is_directory,
                          uint32_t* number) {
  static uint8_t bitmap[MAX_BLOCK_SIZE];
  uint32_t first = (near - 1) / fs->inodes_per_group;
  for (uint32_t i = 0; i < fs->group_count; ++i) {
    uint32_t group_number = (uint32_t)(((uint64_t)first + i) % fs->group_count);
    uint64_t start = (uint64_t)group_number * fs->inodes_per_group;
    struct group group;
    int err = ext2_read_group(fs, group_number, &group);
    if (err != FSD_SUCCESS) {
      return err;
    }
    if (group.free_inodes == 0 || start >= fs->inode_count) {
      continue;
    }
    if (!block_valid(fs, group.inode_bitmap)) {
      return FSD_ERR_CORRUPT;
    }
    err = cache_read((uint64_t)group.inode_bitmap * fs->block_size, bitmap,
                     fs->block_size);
    if (err != FSD_SUCCESS) {
      return err;
    }
    uint32_t index = 0;
    while (index < fs->inodes_per_group &&
           (bitmap[index / 8] & (1u << (index % 8))) != 0) {
      ++index;
    }
    if (index == fs->inodes_per_group || start + index >= fs->inode_count) {
      continue;
    }
    *number = (uint32_t)start + index + 1;
    return *number < fs->first_inode
               ? FSD_ERR_CORRUPT
               : mark_inode(fs, *number, true, is_directory);
  }
  return FSD_ERR_NO_SPACE;
}

// Free the blocks of an inode without any links, and then the inode.
static int destroy(struct ext2* fs, struct file* file, uint32_t number) {
  uint16_t type = file->inode.mode & MODE_TYPE;
  int err = FSD_SUCCESS;
  // Others, and short symlinks, keep something else in place of the pointers.
  if (type == MODE_FILE || type == MODE_DIRECTORY ||
      (type == MODE_SYMLINK && file->inode.sectors != 0)) {
    err = file_shrink(fs, file, 0);
  }
  if (err == FSD_SUCCESS) {
    uint32_t seconds = (uint32_t)(date_now() / 1000000000);
    file->inode.delete_time = seconds != 0 ? seconds : UNKNOWN_DELETE_TIME;
    err = file_store(fs, file);
  }
  return err == FSD_SUCCESS
             ? mark_inode(fs, number, false, type == MODE_DIRECTORY)
             : err;
}

// Write a new inode, replacing all of what was there. A directory has no links yet, as
// e2fsck can only remove it by itself like that.
static int initialise(struct ext2* fs, struct file* file, uint32_t number,
                      const struct directory* parent, uint32_t parent_number,
                      bool is_directory) {
  static uint8_t contents[MAX_BLOCK_SIZE];
  int err = ext2_find_inode(fs, number, &file->position);
  if (err == FSD_SUCCESS) {
    err = cache_read(file->position, &file->inode, MIN_INODE_SIZE);
  }
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (file->inode.links != 0) {
    return FSD_ERR_CORRUPT;  // It was only marked as unused.
  }
  memset(contents, 0, fs->inode_size);
  err = cache_write(file->position, contents, fs->inode_size);
  if (err != FSD_SUCCESS) {
    return err;
  }
  memset(&file->inode, 0, sizeof(file->inode));
  file->inode.mode = is_directory ? MODE_DIRECTORY | 0755 : MODE_FILE | 0644;
  file->inode.links = is_directory ? 0 : 1;
  file->inode.uid = parent->file.inode.uid;
  file->inode.gid = parent->file.inode.gid;
  file->inode.owner_high = parent->file.inode.owner_high;
  file->inode.access_time = (uint32_t)(date_now() / 1000000000);
  if (fs->inode_size >= MIN_INODE_SIZE + EXTRA_SIZE) {
    file->inode.extra_size = EXTRA_SIZE;
  }
  err = file_store(fs, file);
  if (err != FSD_SUCCESS || !is_directory) {
    return err;
  }
  uint8_t type = fs->has_types ? ENTRY_DIRECTORY : 0;
  uint32_t dot_size = entry_size(1);
  memset(contents, 0, fs->block_size);
  set_entry(contents, number, dot_size, type, ".");
  set_entry(contents + dot_size, parent_number, fs->block_size - dot_size, type,
            "..");
  return file_append_block(fs, file, contents);
}

int ext2_create(struct ext2* fs, uint32_t directory_number, const char* name,
                uint32_t type, uint32_t* number) {
  if (!fs->writable) {
    return FSD_ERR_READ_ONLY;
  }
  size_t name_length = strlen(name);
  if (name_length > MAX_NAME_LENGTH) {
    return FSD_ERR_NAME_TOO_LONG;
  }
  bool is_directory = type == FSD_NODE_DIR;
  if (name_length == 0 || (!is_directory && type != FSD_NODE_FILE)) {
    return FSD_ERR_INVALID_ARG;
  }
  struct directory parent;
  struct found found;
  struct place room;
  int err = open_directory(fs, directory_number, &parent);
  if (err != FSD_SUCCESS) {
    return change_finish(fs, err);
  }
  err = search(fs, &parent, name, entry_size(name_length), &found, &room);
  if (err != FSD_ERR_NOT_FOUND) {
    return change_finish(fs,
                         err == FSD_SUCCESS ? FSD_ERR_ALREADY_EXISTS : err);
  }
  if (is_directory && parent.file.inode.links >= MAX_LINKS) {
    return FSD_ERR_NO_SPACE;
  }

  err = change_begin(fs);
  if (err == FSD_SUCCESS) {
    err = remove_index(fs, &parent);
  }
  if (err == FSD_SUCCESS) {
    err = allocate_inode(fs, directory_number, is_directory, number);
  }
  if (err != FSD_SUCCESS) {
    return change_finish(fs, err);
  }
  struct file file;
  err = initialise(fs, &file, *number, &parent, directory_number, is_directory);
  if (err == FSD_SUCCESS) {
    uint8_t entry_type = is_directory ? ENTRY_DIRECTORY : ENTRY_FILE;
    err = add_entry(fs, &parent, &room, *number,
                    fs->has_types ? entry_type : 0, name);
  }
  if (err == FSD_ERR_NO_SPACE) {
    file.inode.links = 0;
    int destroy_err = destroy(fs, &file, *number);
    return change_finish(fs, destroy_err == FSD_SUCCESS ? err : destroy_err);
  }
  if (err == FSD_SUCCESS && is_directory) {
    file.inode.links = 2;  // The other one is its own ".".
    err = file_store(fs, &file);
    ++parent.file.inode.links;
  }
  if (err == FSD_SUCCESS) {
    err = file_store(fs, &parent.file);
  }
  return change_finish(fs, err);
}

int ext2_unlink(struct ext2* fs, uint32_t directory_number, const char* name,
                bool is_directory, uint32_t* number, bool* orphan) {
  if (!fs->writable) {
    return FSD_ERR_READ_ONLY;
  }
  struct directory parent;
  struct found found;
  struct place room;
  struct file file;
  int err = open_directory(fs, directory_number, &parent);
  if (err == FSD_SUCCESS) {
    err = search(fs, &parent, name, fs->block_size + 1, &found, &room);
  }
  if (err == FSD_SUCCESS) {
    err = file_load(fs, found.number, &file);
  }
  if (err != FSD_SUCCESS) {
    return change_finish(fs, err);
  }
  if (((file.inode.mode & MODE_TYPE) == MODE_DIRECTORY) != is_directory) {
    return is_directory ? FSD_ERR_NOT_DIR : FSD_ERR_IS_DIR;
  }
  // Several inodes can share these blocks, which is not supported.
  if (file.inode.attributes != 0) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  if (file.inode.links == 0 || found.number < fs->first_inode) {
    return change_finish(fs, FSD_ERR_CORRUPT);
  }
  if (is_directory) {
    struct ext2_inode inode;
    bool empty = false;
    err = ext2_get_inode(fs, found.number, &inode);
    if (err == FSD_SUCCESS) {
      err = is_empty(fs, &inode, &empty);
    }
    if (err != FSD_SUCCESS || !empty) {
      return change_finish(fs, err == FSD_SUCCESS ? FSD_ERR_NOT_EMPTY : err);
    }
    if (file.inode.size_high != 0) {
      return FSD_ERR_NOT_SUPPORTED;
    }
  }

  *number = found.number;
  *orphan = is_directory || file.inode.links == 1;
  err = change_begin(fs);
  if (err == FSD_SUCCESS) {
    err = remove_index(fs, &parent);
  }
  // Without links, e2fsck removes the name too. The other way around, it would not know
  // whether to give the file another name.
  if (err == FSD_SUCCESS && *orphan) {
    file.inode.links = 0;
    err = file_store_same_time(fs, &file);
    ++fs->orphans;
  }
  if (err == FSD_SUCCESS) {
    err = remove_entry(fs, &found);
  }
  if (err == FSD_SUCCESS && !*orphan) {
    --file.inode.links;
    err = file_store_same_time(fs, &file);
  }
  if (is_directory && parent.file.inode.links > 2) {
    --parent.file.inode.links;
  }
  if (err == FSD_SUCCESS) {
    err = file_store(fs, &parent.file);
  }
  return change_finish(fs, err);
}

// Whether a directory is another one, or somewhere below it.
static int is_within(const struct ext2* fs, uint32_t directory,
                     uint32_t other, bool* within) {
  *within = false;
  for (uint32_t i = 0; i < fs->inode_count; ++i) {
    if (directory == other) {
      *within = true;
      return FSD_SUCCESS;
    }
    if (directory == EXT2_ROOT_INODE) {
      return FSD_SUCCESS;
    }
    struct ext2_inode inode;
    int err = ext2_get_inode(fs, directory, &inode);
    if (err == FSD_SUCCESS) {
      err = ext2_lookup(fs, &inode, "..", &directory);
    }
    if (err != FSD_SUCCESS) {
      return err == FSD_ERR_NOT_FOUND ? FSD_ERR_CORRUPT : err;
    }
  }
  return FSD_ERR_CORRUPT;  // It goes around in circles.
}

// Check what a rename would replace.
static int check_replaced(const struct ext2* fs, uint32_t number,
                          bool is_directory, struct file* file) {
  int err = file_load(fs, number, file);
  if (err != FSD_SUCCESS) {
    return err;
  }
  if (((file->inode.mode & MODE_TYPE) == MODE_DIRECTORY) != is_directory) {
    return is_directory ? FSD_ERR_NOT_DIR : FSD_ERR_IS_DIR;
  }
  if (file->inode.links == 0 || number < fs->first_inode) {
    return FSD_ERR_CORRUPT;
  }
  if (file->inode.attributes != 0 ||
      (is_directory && file->inode.size_high != 0)) {
    return FSD_ERR_NOT_SUPPORTED;
  }
  if (!is_directory) {
    return FSD_SUCCESS;
  }
  struct ext2_inode inode;
  bool empty = false;
  err = ext2_get_inode(fs, number, &inode);
  if (err == FSD_SUCCESS) {
    err = is_empty(fs, &inode, &empty);
  }
  return err == FSD_SUCCESS && !empty ? FSD_ERR_NOT_EMPTY : err;
}

static uint8_t entry_type_of(const struct ext2* fs, const struct place* place,
                             int* err) {
  struct entry_header header = {0};
  if (*err == FSD_SUCCESS) {
    *err = cache_read(place_offset(fs, place), &header, sizeof(header));
  }
  return header.type;
}

// Make an entry refer to another inode, with a single write.
static int replace_entry(const struct ext2* fs, const struct place* place,
                         uint32_t number, uint8_t type) {
  struct entry_header header;
  int err = cache_read(place_offset(fs, place), &header, sizeof(header));
  header.inode = number;
  header.type = type;
  return err == FSD_SUCCESS
             ? cache_write(place_offset(fs, place), &header, sizeof(header))
             : err;
}

int ext2_rename(struct ext2* fs, uint32_t from_number, const char* name,
                uint32_t to_number, const char* new_name, uint32_t* replaced,
                bool* orphan) {
  *orphan = false;
  if (!fs->writable) {
    return FSD_ERR_READ_ONLY;
  }
  size_t new_length = strlen(new_name);
  if (new_length == 0) {
    return FSD_ERR_INVALID_ARG;
  }
  if (new_length > MAX_NAME_LENGTH) {
    return FSD_ERR_NAME_TOO_LONG;
  }
  // There may only be one copy of each inode while it changes.
  struct directory directories[2];
  struct directory* from = &directories[0];
  struct directory* to = from_number == to_number ? from : &directories[1];
  struct found old;
  struct found target;
  struct place room;
  struct place unused;
  struct file moved;
  struct file replaced_file;
  uint32_t no_room = fs->block_size + 1;
  int err = open_directory(fs, from_number, from);
  if (err == FSD_SUCCESS && to != from) {
    err = open_directory(fs, to_number, to);
  }
  if (err == FSD_SUCCESS) {
    err = search(fs, from, name, no_room, &old, &unused);
  }
  if (err == FSD_SUCCESS) {
    err = file_load(fs, old.number, &moved);
  }
  if (err != FSD_SUCCESS) {
    return change_finish(fs, err);
  }
  bool is_directory = (moved.inode.mode & MODE_TYPE) == MODE_DIRECTORY;
  uint8_t type = entry_type_of(fs, &old.entry, &err);

  if (err == FSD_SUCCESS && is_directory) {
    bool within;
    err = is_within(fs, to_number, old.number, &within);
    if (err == FSD_SUCCESS && within) {
      return FSD_ERR_INVALID_ARG;
    }
  }
  bool replaces = false;
  if (err == FSD_SUCCESS) {
    err = search(fs, to, new_name, entry_size(new_length), &target, &room);
    if (err == FSD_SUCCESS) {
      if (target.number == old.number) {
        return FSD_SUCCESS;  // Both are names of the same file already.
      }
      replaces = true;
      err = check_replaced(fs, target.number, is_directory, &replaced_file);
    } else if (err == FSD_ERR_NOT_FOUND) {
      err = FSD_SUCCESS;
    }
  }
  struct found parent_entry;
  bool changes_parent = is_directory && to != from;
  if (err == FSD_SUCCESS && changes_parent) {
    struct directory directory = {.file = moved};
    err = ext2_get_inode(fs, old.number, &directory.inode);
    if (err == FSD_SUCCESS) {
      err = search(fs, &directory, "..", no_room, &parent_entry, &unused);
      err = err == FSD_ERR_NOT_FOUND ? FSD_ERR_CORRUPT : err;
    }
    if (err == FSD_SUCCESS && !replaces &&
        to->file.inode.links >= MAX_LINKS) {
      err = FSD_ERR_NO_SPACE;
    }
  }
  if (err != FSD_SUCCESS) {
    return change_finish(fs, err);
  }

  err = change_begin(fs);
  if (err == FSD_SUCCESS) {
    err = remove_index(fs, from);
  }
  if (err == FSD_SUCCESS && to != from) {
    err = remove_index(fs, to);
  }
  // First give it the new name. It has both for a while.
  if (err == FSD_SUCCESS) {
    err = replaces ? replace_entry(fs, &target.entry, old.number, type)
                   : add_entry(fs, to, &room, old.number, type, new_name);
  }
  if (err == FSD_SUCCESS && replaces) {
    *replaced = target.number;
    *orphan = is_directory || replaced_file.inode.links == 1;
    replaced_file.inode.links = *orphan ? 0 : replaced_file.inode.links - 1;
    err = file_store_same_time(fs, &replaced_file);
    fs->orphans += *orphan;
  }
  if (err == FSD_SUCCESS && changes_parent) {
    err = cache_write(place_offset(fs, &parent_entry.entry), &to_number,
                      sizeof(to_number));
  }
  // Adding the new one can have changed what is around the old one.
  if (err == FSD_SUCCESS) {
    err = ext2_get_inode(fs, from_number, &from->inode);
  }
  if (err == FSD_SUCCESS) {
    err = search(fs, from, name, no_room, &old, &unused);
  }
  if (err == FSD_SUCCESS) {
    err = remove_entry(fs, &old);
  }
  if (is_directory) {
    // The one which was replaced also had a link to its parent.
    if (from->file.inode.links > 2 && (to != from || replaces)) {
      --from->file.inode.links;
    }
    if (to != from && !replaces) {
      ++to->file.inode.links;
    }
  }
  if (err == FSD_SUCCESS) {
    err = file_store(fs, &from->file);
  }
  if (err == FSD_SUCCESS && to != from) {
    err = file_store(fs, &to->file);
  }
  return change_finish(fs, err);
}

int ext2_free_inode(struct ext2* fs, uint32_t number) {
  if (!fs->writable) {
    return FSD_ERR_READ_ONLY;
  }
  struct file file;
  int err = file_load(fs, number, &file);
  if (err == FSD_SUCCESS && (file.inode.links != 0 || fs->orphans == 0)) {
    err = FSD_ERR_CORRUPT;
  }
  if (err == FSD_SUCCESS) {
    err = change_begin(fs);
  }
  if (err == FSD_SUCCESS) {
    err = destroy(fs, &file, number);
  }
  if (err == FSD_SUCCESS) {
    --fs->orphans;
  }
  return change_finish(fs, err);
}
