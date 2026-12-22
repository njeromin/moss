/* Run from the repository root:
 cc -std=c11 -Wall -Wextra -Werror -Icommon/include tests/common/cpio_test.c \
 common/cpio.c common/memory.c common/strings.c -o /tmp/cpio_test \
 && /tmp/cpio_test
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <common/cpio.h>

static size_t add(char* out, size_t at, const char* name, const char* data) {
  size_t name_size = strlen(name) + 1;
  size_t size = strlen(data);
  memset(out + at, '0', 110);
  memcpy(out + at, "070701", 6);
  char digits[9];
  snprintf(digits, sizeof(digits), "%08x", (uint32_t)size);
  memcpy(out + at + 54, digits, 8);
  snprintf(digits, sizeof(digits), "%08X", (uint32_t)name_size);
  memcpy(out + at + 94, digits, 8);
  memcpy(out + at + 110, name, name_size);
  at = (at + 110 + name_size + 3) & ~(size_t)3;
  memcpy(out + at, data, size);
  return (at + size + 3) & ~(size_t)3;
}

int main(void) {
  static char archive[1024];
  size_t second = add(archive, 0, "one", "first");
  size_t trailer = add(archive, second, "two", "second!");
  size_t size = add(archive, trailer, "TRAILER!!!", "");

  struct cpio_file file;
  assert(cpio_find(archive, size, "two", &file) == 0);
  assert(file.size == 7 && memcmp(file.data, "second!", 7) == 0);
  assert(cpio_find(archive, size, "tw", &file) == -1);
  assert(cpio_find(archive, size, "TRAILER!!!", &file) == -1);

  // Every truncation fails cleanly. Copy each to its own allocation so that
  // tools such as Valgrind can detect reads past the end.
  for (size_t length = 0; length < trailer + 121; ++length) {
    char* copy = malloc(length + 1);
    memcpy(copy, archive, length);
    size_t offset = 0;
    int result;
    while ((result = cpio_next(copy, length, &offset, &file)) == 1) {
      assert((const char*)file.data + file.size <= copy + length);
    }
    assert(result == -1);
    free(copy);
  }

  // Oversized fields, bad digits and unterminated names are rejected.
  size_t offset = 0;
  memcpy(archive + 54, "ffffffff", 8);
  assert(cpio_next(archive, size, &offset, &file) == -1);
  memcpy(archive + 54, "0000000g", 8);
  assert(cpio_next(archive, size, &offset, &file) == -1);
  memcpy(archive + 54, "00000005", 8);
  memcpy(archive + 94, "00000003", 8);
  assert(cpio_next(archive, size, &offset, &file) == -1);
  assert(offset == 0);
  return 0;
}
