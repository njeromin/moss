#include <common/cpio.h>

#include <stdbool.h>
#include <common/memory.h>
#include <common/strings.h>

#define MAGIC "070701"
#define TRAILER "TRAILER!!!"

// Every field after the magic is eight hexadecimal digits.
struct header {
  char magic[6];
  char ino[8];
  char mode[8];
  char uid[8];
  char gid[8];
  char nlink[8];
  char mtime[8];
  char filesize[8];
  char major[8];
  char minor[8];
  char rmajor[8];
  char rminor[8];
  char namesize[8];
  char check[8];
};

static bool parse_hex(const char digits[8], uint32_t* out) {
  uint32_t value = 0;
  for (size_t i = 0; i < 8; ++i) {
    char c = digits[i];
    uint32_t digit;
    if (c >= '0' && c <= '9') {
      digit = (uint32_t)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = (uint32_t)(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      digit = (uint32_t)(c - 'A' + 10);
    } else {
      return false;
    }
    value = (value << 4) | digit;
  }
  *out = value;
  return true;
}

static bool strings_equal(const char* a, const char* b) {
  while (*a != '\0' && *a == *b) {
    ++a;
    ++b;
  }
  return *a == *b;
}

int cpio_next(const void* archive, size_t archive_size, size_t* offset,
              struct cpio_file* file) {
  if (archive == NULL || offset == NULL || file == NULL ||
      *offset > archive_size ||
      archive_size - *offset < sizeof(struct header)) {
    return -1;
  }
  const char* base = archive;
  const struct header* header = (const struct header*)(base + *offset);
  for (size_t i = 0; i < sizeof(header->magic); ++i) {
    if (header->magic[i] != MAGIC[i]) {
      return -1;
    }
  }
  uint32_t name_size;
  uint32_t file_size;
  if (!parse_hex(header->namesize, &name_size) ||
      !parse_hex(header->filesize, &file_size)) {
    return -1;
  }

  // Sizes are 32-bit, so these sums cannot overflow a 64-bit size_t.
  size_t name_offset = *offset + sizeof(struct header);
  size_t data_offset = align_up(name_offset + name_size, 4);
  size_t name_length;
  if (data_offset > archive_size || file_size > archive_size - data_offset ||
      string_length_bounded(base + name_offset, name_size, &name_length) != 0) {
    return -1;
  }
  file->name = base + name_offset;
  file->data = base + data_offset;
  file->size = file_size;
  if (strings_equal(file->name, TRAILER)) {
    return 0;
  }
  *offset = align_up(data_offset + file_size, 4);
  return 1;
}

int cpio_find(const void* archive, size_t archive_size, const char* name,
              struct cpio_file* file) {
  size_t offset = 0;
  while (cpio_next(archive, archive_size, &offset, file) == 1) {
    if (strings_equal(file->name, name)) {
      return 0;
    }
  }
  return -1;
}
