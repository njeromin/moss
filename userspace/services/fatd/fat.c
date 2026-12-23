#include "fat.h"

#include <stdint.h>
#include <string.h>
#include "common/endian.h"

// The first sector. Only has bytes, as numbers in it are not aligned.
struct boot_sector {
  uint8_t unused1[11];
  uint8_t bytes_per_sector[2];
  uint8_t sectors_per_cluster;
  uint8_t reserved_sectors[2];
  uint8_t fat_count;
  uint8_t unused2[5];
  uint8_t sectors_per_fat_16[2];  // Zero for FAT32, but not for older ones.
  uint8_t unused3[8];
  uint8_t total_sectors[4];
  uint8_t sectors_per_fat[4];
  uint8_t unused4[4];
  uint8_t root_cluster[4];
  uint8_t unused5[18];
  uint8_t label_signature;  // Says whether there is a label.
  uint8_t unused6[4];
  uint8_t label[11];
  uint8_t unused7[428];
  uint8_t signature[2];
};

_Static_assert(sizeof(struct boot_sector) == 512, "matches the disk");

static const uint8_t boot_signature[2] = {0x55, 0xaa};

// Each cluster has a link to the next one in the FAT.
#define LINK_SIZE 4
#define LINK_MASK 0x0fffffff     // The other bits are reserved.
#define END_OF_CHAIN 0x0ffffff8  // Or more.
#define FIRST_CLUSTER 2
// Larger links have other meanings, such as the end of a file.
#define MAX_CLUSTERS (0x0ffffff7 - FIRST_CLUSTER)

#define LABEL_SIZE 11
#define LABEL_SIGNATURE 0x29
static const uint8_t no_label[LABEL_SIZE] = {'N', 'O', ' ', 'N', 'A', 'M',
                                             'E', ' ', ' ', ' ', ' '};

static bool is_power_of_two(uint32_t value) {
  return value != 0 && (value & (value - 1)) == 0;
}

bool fat_open(struct fat* fat) {
  struct boot_sector boot;
  if (!read_disk(0, &boot, sizeof(boot)) ||
      memcmp(boot.signature, boot_signature, sizeof(boot_signature)) != 0) {
    return false;
  }

  uint32_t bytes_per_sector = read_le16(boot.bytes_per_sector);
  uint32_t sectors_per_cluster = boot.sectors_per_cluster;
  uint32_t reserved_sectors = read_le16(boot.reserved_sectors);
  uint32_t fat_count = boot.fat_count;
  uint32_t total_sectors = read_le32(boot.total_sectors);
  uint32_t sectors_per_fat = read_le32(boot.sectors_per_fat);
  uint32_t root_cluster = read_le32(boot.root_cluster);

  if (bytes_per_sector < 512 || bytes_per_sector > 4096 ||
      !is_power_of_two(bytes_per_sector) ||
      !is_power_of_two(sectors_per_cluster) || reserved_sectors == 0 ||
      fat_count == 0 || sectors_per_fat == 0 ||
      read_le16(boot.sectors_per_fat_16) != 0) {
    return false;
  }

  // The clusters come after all copies of the FAT.
  uint64_t data_sector =
      reserved_sectors + (uint64_t)fat_count * sectors_per_fat;
  if (data_sector >= total_sectors) {
    return false;
  }
  uint32_t cluster_count =
      (uint32_t)(total_sectors - data_sector) / sectors_per_cluster;
  // Every cluster needs a link, or looking one up would read something else.
  uint64_t links = (uint64_t)sectors_per_fat * bytes_per_sector / LINK_SIZE;
  if (cluster_count > MAX_CLUSTERS || cluster_count + FIRST_CLUSTER > links ||
      root_cluster < FIRST_CLUSTER ||
      root_cluster >= cluster_count + FIRST_CLUSTER) {
    return false;
  }

  *fat = (struct fat){
      .bytes_per_sector = bytes_per_sector,
      .sectors_per_cluster = sectors_per_cluster,
      .fat_start = (uint64_t)reserved_sectors * bytes_per_sector,
      .data_start = data_sector * bytes_per_sector,
      .cluster_count = cluster_count,
      .root_cluster = root_cluster,
  };
  return true;
}

static uint32_t bytes_per_cluster(const struct fat* fat) {
  return fat->sectors_per_cluster * fat->bytes_per_sector;
}

// Where a cluster is on the disk, in bytes.
static uint64_t cluster_offset(const struct fat* fat, uint32_t cluster) {
  return fat->data_start +
         (uint64_t)(cluster - FIRST_CLUSTER) * bytes_per_cluster(fat);
}

// Look up the cluster after this one. Returns false if the disk cannot be read.
static bool next_cluster(const struct fat* fat, uint32_t cluster,
                         uint32_t* next) {
  uint8_t link[LINK_SIZE];

  uint64_t pos = fat->fat_start + (uint64_t)cluster * LINK_SIZE;

  if (!read_disk(pos, link, sizeof(link))) {
    return false;
  }

  *next = read_le32(link) & LINK_MASK;
  return true;
}

// Whether this is a cluster on the disk, rather than the end of a file or damage.
static bool is_cluster(const struct fat* fat, uint32_t cluster) {
  return cluster >= FIRST_CLUSTER &&
         cluster - FIRST_CLUSTER < fat->cluster_count;
}

bool fat_read(const struct fat* fat, const struct fat_file* file,
              uint64_t offset, void* buffer, size_t length, size_t* actual) {
  // At or past end of file.
  if (offset >= file->size) {
    *actual = 0;
    return true;
  }

  // Trim length so we don't go past the file.
  if (length > file->size - offset) {
    length = file->size - offset;
  }

  // Skip the clusters before the offset. The file has not ended yet, so there has to be
  // a next cluster each time.
  uint32_t cluster_size = bytes_per_cluster(fat);
  uint32_t cluster = file->first_cluster;
  for (uint64_t skip = offset / cluster_size; skip != 0; --skip) {
    if (!is_cluster(fat, cluster) || !next_cluster(fat, cluster, &cluster)) {
      return false;
    }
  }

  // Only the first cluster may be read from somewhere other than its start.
  size_t within = offset % cluster_size;
  size_t done = 0;
  while (done < length) {
    if (!is_cluster(fat, cluster)) {
      return false;
    }
    size_t count = cluster_size - within;
    if (count > length - done) {
      count = length - done;
    }
    if (!read_disk(cluster_offset(fat, cluster) + within,
                   (uint8_t*)buffer + done, count)) {
      return false;
    }
    done += count;
    within = 0;
    if (done < length && !next_cluster(fat, cluster, &cluster)) {
      return false;
    }
  }

  *actual = done;

  return true;
}

// What a directory has on the disk, one after the other.
struct raw_dirent {
  uint8_t name[8];  // Padded with spaces, like the extension.
  uint8_t extension[3];
  uint8_t attributes;
  uint8_t lower_case;
  uint8_t unused1[7];
  uint8_t cluster_high[2];
  uint8_t unused2[4];
  uint8_t cluster_low[2];
  uint8_t size[4];
};

_Static_assert(sizeof(struct raw_dirent) == 32, "matches the disk");

#define DIRENT_END 0x00  // In place of the first character of a name.
#define DIRENT_DELETED 0xe5
#define DIRENT_ESCAPED_E5 0x05  // The name really starts with that character.

#define ATTRIBUTE_LABEL 0x08
#define ATTRIBUTE_DIRECTORY 0x10
#define ATTRIBUTES_LONG_NAME 0x0f

#define LOWER_CASE_NAME 0x08
#define LOWER_CASE_EXTENSION 0x10

// The limit of FAT, which also ends chains that go round in circles.
#define MAX_DIRECTORY_SIZE (65536 * sizeof(struct raw_dirent))

// Long names are in entries before the one of the file, which older systems ignore. The
// last part of the name comes first. Characters are in UTF-16.
struct raw_long_name {
  uint8_t order;  // Counts down to one.
  uint8_t part1[10];
  uint8_t attributes;
  uint8_t unused1;
  uint8_t checksum;  // Of the short name.
  uint8_t part2[12];
  uint8_t unused2[2];
  uint8_t part3[4];
};

_Static_assert(sizeof(struct raw_long_name) == sizeof(struct raw_dirent),
               "matches the disk");

#define LONG_NAME_FIRST 0x40  // Set in the order of the first of these entries.
#define LONG_NAME_UNITS 13    // In each entry.
#define LONG_NAME_MAX_ENTRIES 20

struct long_name {
  uint16_t units[LONG_NAME_MAX_ENTRIES * LONG_NAME_UNITS];
  size_t length;   // Zero if there is none.
  uint32_t order;  // Of the last entry. The name is complete at one.
  uint8_t checksum;
};

// Goes through a directory.
struct walk {
  uint64_t position;
  uint32_t cluster;       // Has the position, or ends there.
  uint64_t entry_offset;  // On the disk, of the last entry.
};

static enum fat_result walk_cluster(const struct fat* fat, struct walk* walk) {
  uint32_t next;
  if (!next_cluster(fat, walk->cluster, &next)) {
    return FAT_FAILED;
  }
  if (next >= END_OF_CHAIN) {
    return FAT_NONE;
  }
  walk->cluster = next;
  return is_cluster(fat, next) ? FAT_FOUND : FAT_FAILED;
}

static enum fat_result walk_start(const struct fat* fat,
                                  const struct fat_file* directory,
                                  uint64_t position, struct walk* walk) {
  if (!is_cluster(fat, directory->first_cluster) ||
      position % sizeof(struct raw_dirent) != 0 ||
      position > MAX_DIRECTORY_SIZE) {
    return FAT_FAILED;
  }
  *walk =
      (struct walk){.position = position, .cluster = directory->first_cluster};
  enum fat_result result = FAT_FOUND;
  uint64_t skip = position == 0 ? 0 : (position - 1) / bytes_per_cluster(fat);
  for (; skip != 0 && result == FAT_FOUND; --skip) {
    result = walk_cluster(fat, walk);
  }
  return result;
}

// Read the entry at the position, and move on. Finding none leaves the position.
static enum fat_result walk_next(const struct fat* fat, struct walk* walk,
                                 struct raw_dirent* raw) {
  uint32_t within = (uint32_t)(walk->position % bytes_per_cluster(fat));
  if (within == 0 && walk->position != 0) {
    enum fat_result result = walk_cluster(fat, walk);
    if (result != FAT_FOUND) {
      return result;
    }
  }
  if (walk->position >= MAX_DIRECTORY_SIZE ||
      !read_disk(cluster_offset(fat, walk->cluster) + within, raw,
                 sizeof(*raw))) {
    return FAT_FAILED;
  }
  if (raw->name[0] == DIRENT_END) {
    return FAT_NONE;
  }
  walk->entry_offset = cluster_offset(fat, walk->cluster) + within;
  walk->position += sizeof(*raw);
  return FAT_FOUND;
}

static void add_long_name(struct long_name* name,
                          const struct raw_dirent* raw) {
  struct raw_long_name part;
  memcpy(&part, raw, sizeof(part));
  uint32_t order = part.order;
  if ((order & LONG_NAME_FIRST) != 0) {
    order &= ~(uint32_t)LONG_NAME_FIRST;
    name->length = order <= LONG_NAME_MAX_ENTRIES ? order * LONG_NAME_UNITS : 0;
    name->checksum = part.checksum;
  } else if (order + 1 != name->order || part.checksum != name->checksum) {
    name->length = 0;
  }
  name->order = order;
  if (name->length == 0 || order == 0) {
    name->length = 0;
    return;
  }
  uint8_t bytes[LONG_NAME_UNITS * 2];
  memcpy(bytes, part.part1, sizeof(part.part1));
  memcpy(bytes + 10, part.part2, sizeof(part.part2));
  memcpy(bytes + 22, part.part3, sizeof(part.part3));
  uint16_t* units = &name->units[(order - 1) * LONG_NAME_UNITS];
  for (size_t i = 0; i < LONG_NAME_UNITS; ++i) {
    units[i] = read_le16(&bytes[i * 2]);
  }
}

static uint8_t short_name_checksum(const struct raw_dirent* raw) {
  uint8_t bytes[sizeof(raw->name) + sizeof(raw->extension)];
  memcpy(bytes, raw->name, sizeof(raw->name));
  memcpy(bytes + sizeof(raw->name), raw->extension, sizeof(raw->extension));
  uint8_t sum = 0;
  for (size_t i = 0; i < sizeof(bytes); ++i) {
    sum = (uint8_t)((sum << 7 | sum >> 1) + bytes[i]);
  }
  return sum;
}

// Write a character as UTF-8. Returns how many bytes it has.
static size_t encode(uint32_t character, char out[4]) {
  if (character < 0x80) {
    out[0] = (char)character;
    return 1;
  }
  size_t count = character < 0x800 ? 2 : character < 0x10000 ? 3 : 4;
  for (size_t i = count - 1; i != 0; --i) {
    out[i] = (char)(0x80 | (character & 0x3f));
    character >>= 6;
  }
  out[0] = (char)((0xf00 >> count & 0xff) | character);
  return count;
}

// Returns false if there is no long name for this entry, or it cannot be used.
static bool get_long_name(const struct long_name* name,
                          const struct raw_dirent* raw,
                          char out[FAT_MAX_NAME]) {
  if (name->length == 0 || name->order != 1 ||
      name->checksum != short_name_checksum(raw)) {
    return false;
  }
  size_t length = 0;
  for (size_t i = 0; i < name->length && name->units[i] != 0; ++i) {
    uint32_t character = name->units[i];
    if (character >= 0xd800 && character < 0xe000) {
      // Larger characters are in two halves.
      uint32_t low = i + 1 < name->length ? name->units[i + 1] : 0;
      if (character >= 0xdc00 || low < 0xdc00 || low >= 0xe000) {
        return false;
      }
      character = 0x10000 + ((character - 0xd800) << 10) + (low - 0xdc00);
      ++i;
    }
    char bytes[4];
    size_t count = encode(character, bytes);
    if (character < ' ' || character == '/' || length + count >= FAT_MAX_NAME) {
      return false;
    }
    memcpy(out + length, bytes, count);
    length += count;
  }
  out[length] = '\0';
  return length != 0 && strcmp(out, ".") != 0 && strcmp(out, "..") != 0;
}

// Short names have one byte for each character. The disk does not say what those from 0x80
// mean, so this is code page 437, the most common one. Others give wrong characters, but
// names still differ from each other.
static const uint16_t code_page[128] = {
    0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea,
    0x00eb, 0x00e8, 0x00ef, 0x00ee, 0x00ec, 0x00c4, 0x00c5, 0x00c9, 0x00e6,
    0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9, 0x00ff, 0x00d6, 0x00dc,
    0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1, 0x00ed, 0x00f3, 0x00fa,
    0x00f1, 0x00d1, 0x00aa, 0x00ba, 0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc,
    0x00a1, 0x00ab, 0x00bb, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561,
    0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b,
    0x2510, 0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
    0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567, 0x2568,
    0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518,
    0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580, 0x03b1, 0x00df, 0x0393,
    0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4, 0x03a6, 0x0398, 0x03a9, 0x03b4,
    0x221e, 0x03c6, 0x03b5, 0x2229, 0x2261, 0x00b1, 0x2265, 0x2264, 0x2320,
    0x2321, 0x00f7, 0x2248, 0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2,
    0x25a0, 0x00a0,
};

static size_t add_short_part(const uint8_t* part, size_t size, bool lower_case,
                             char* out) {
  while (size != 0 && part[size - 1] == ' ') {
    --size;
  }
  size_t length = 0;
  for (size_t i = 0; i < size; ++i) {
    uint32_t c = part[i];
    if (lower_case && c >= 'A' && c <= 'Z') {
      c = c - 'A' + 'a';
    } else if (c < ' ' || c == '/') {
      c = '_';  // Not allowed in names.
    } else if (c >= 0x80) {
      c = code_page[c - 0x80];
    }
    length += encode(c, out + length);
  }
  return length;
}

// Returns false if there is no name.
static bool get_short_name(const struct raw_dirent* raw,
                           char out[FAT_MAX_NAME]) {
  uint8_t name[sizeof(raw->name)];
  memcpy(name, raw->name, sizeof(name));
  if (name[0] == DIRENT_ESCAPED_E5) {
    name[0] = DIRENT_DELETED;
  }
  size_t length = add_short_part(name, sizeof(name),
                                 raw->lower_case & LOWER_CASE_NAME, out);
  if (length == 0) {
    return false;
  }
  out[length] = '.';
  size_t extension =
      add_short_part(raw->extension, sizeof(raw->extension),
                     raw->lower_case & LOWER_CASE_EXTENSION, out + length + 1);
  length += extension != 0 ? extension + 1 : 0;
  out[length] = '\0';
  return strcmp(out, ".") != 0 && strcmp(out, "..") != 0;
}

static enum fat_result walk_file(const struct fat* fat, struct walk* walk,
                                 struct fat_dirent* entry) {
  struct long_name long_name = {0};
  struct raw_dirent raw;
  enum fat_result result;
  while ((result = walk_next(fat, walk, &raw)) == FAT_FOUND) {
    if (raw.name[0] == DIRENT_DELETED) {
      long_name.length = 0;
      continue;
    }
    if (raw.attributes == ATTRIBUTES_LONG_NAME) {
      add_long_name(&long_name, &raw);
      continue;
    }
    if ((raw.attributes & ATTRIBUTE_LABEL) == 0 &&
        (get_long_name(&long_name, &raw, entry->name) ||
         get_short_name(&raw, entry->name))) {
      bool is_dir = (raw.attributes & ATTRIBUTE_DIRECTORY) != 0;
      uint32_t cluster = (uint32_t)read_le16(raw.cluster_high) << 16 |
                         read_le16(raw.cluster_low);
      entry->file = (struct fat_file){
          .first_cluster = cluster & LINK_MASK,
          .size = is_dir ? 0 : read_le32(raw.size),
          .is_dir = is_dir,
          .entry_offset = walk->entry_offset,
      };
      return FAT_FOUND;
    }
    long_name.length = 0;
  }
  return result;
}

enum fat_result fat_readdir(const struct fat* fat,
                            const struct fat_file* directory,
                            uint64_t* position, struct fat_dirent* entry) {
  struct walk walk;
  enum fat_result result = walk_start(fat, directory, *position, &walk);
  if (result == FAT_FOUND) {
    result = walk_file(fat, &walk, entry);
  }
  if (result == FAT_FOUND) {
    *position = walk.position;
  }
  return result;
}

static enum fat_result copy_label(const uint8_t bytes[LABEL_SIZE],
                                  char label[FAT_MAX_LABEL]) {
  size_t length = add_short_part(bytes, LABEL_SIZE, false, label);
  label[length] = '\0';
  return length != 0 ? FAT_FOUND : FAT_NONE;
}

enum fat_result fat_label(const struct fat* fat, char label[FAT_MAX_LABEL]) {
  // It has an entry in the root directory, like a file.
  const struct fat_file root = {.first_cluster = fat->root_cluster,
                                .is_dir = true};
  struct walk walk;
  struct raw_dirent raw;
  enum fat_result result = walk_start(fat, &root, 0, &walk);
  while (result == FAT_FOUND) {
    result = walk_next(fat, &walk, &raw);
    if (result == FAT_FOUND && raw.name[0] != DIRENT_DELETED &&
        raw.attributes != ATTRIBUTES_LONG_NAME &&
        (raw.attributes & ATTRIBUTE_LABEL) != 0) {
      uint8_t bytes[LABEL_SIZE];
      memcpy(bytes, raw.name, sizeof(raw.name));
      memcpy(bytes + sizeof(raw.name), raw.extension, sizeof(raw.extension));
      if (bytes[0] == DIRENT_ESCAPED_E5) {
        bytes[0] = DIRENT_DELETED;
      }
      return copy_label(bytes, label);
    }
  }
  if (result != FAT_NONE) {
    return result;
  }
  // Some systems only write the copy in the first sector.
  struct boot_sector boot;
  if (!read_disk(0, &boot, sizeof(boot))) {
    return FAT_FAILED;
  }
  if (boot.label_signature != LABEL_SIGNATURE ||
      memcmp(boot.label, no_label, sizeof(no_label)) == 0) {
    return FAT_NONE;
  }
  return copy_label(boot.label, label);
}

static char lower(char c) {
  return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool same_name(const char* a, const char* b) {
  while (*a != '\0' && lower(*a) == lower(*b)) {
    ++a;
    ++b;
  }
  return lower(*a) == lower(*b);
}

enum fat_result fat_lookup(const struct fat* fat,
                           const struct fat_file* directory, const char* name,
                           struct fat_file* found) {
  struct walk walk;
  struct fat_dirent entry;
  enum fat_result result = walk_start(fat, directory, 0, &walk);
  while (result == FAT_FOUND) {
    result = walk_file(fat, &walk, &entry);
    if (result == FAT_FOUND && same_name(entry.name, name)) {
      *found = entry.file;
      return FAT_FOUND;
    }
  }
  return result;
}
