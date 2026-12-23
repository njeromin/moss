/* Host test of fatd's reader for FAT. Run from the repository root:
 truncate -s 64M /tmp/fat.img && mkfs.fat -F 32 -n TEST /tmp/fat.img
 echo hello > /tmp/hello.txt && mcopy -i /tmp/fat.img /tmp/hello.txt ::
 mmd -i /tmp/fat.img ::docs
 mcopy -i /tmp/fat.img /tmp/hello.txt "::docs/A long näme.txt"
 cc -std=c11 -g -Wall -Wextra -Wconversion -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Icommon/include -Iuserspace/services/fatd \
 tests/fat/fat_test.c userspace/services/fatd/fat.c common/endian.c \
 -o /tmp/fat_test && /tmp/fat_test /tmp/fat.img
 */
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "fat.h"

static FILE* image;

// What fat.c uses to read the disk. fatd has its own.
bool read_disk(uint64_t offset, void* buffer, size_t length) {
  return fseek(image, (long)offset, SEEK_SET) == 0 &&
         fread(buffer, 1, length, image) == length;
}

static void test_open(void) {
  // What fsck.fat -vn shows for the image made above.
  struct fat fat;
  assert(fat_open(&fat));
  assert(fat.bytes_per_sector == 512);
  assert(fat.sectors_per_cluster == 1);
  assert(fat.fat_start == 16384);
  assert(fat.data_start == 1049600);
  assert(fat.cluster_count == 129022);
  assert(fat.root_cluster == 2);
}

static void test_read(void) {
  struct fat fat;
  assert(fat_open(&fat));
  // hello.txt, which is the first file on the image and so comes after the root.
  struct fat_file file = {.first_cluster = 3, .size = 6};
  char text[16];
  size_t actual;
  assert(fat_read(&fat, &file, 0, text, sizeof(text), &actual));
  assert(actual == 6 && memcmp(text, "hello\n", 6) == 0);
  assert(fat_read(&fat, &file, 1, text, 3, &actual));
  assert(actual == 3 && memcmp(text, "ell", 3) == 0);
  assert(fat_read(&fat, &file, 6, text, sizeof(text), &actual) && actual == 0);
  assert(fat_read(&fat, &file, UINT64_MAX, text, 1, &actual) && actual == 0);

  // The chain ends after one cluster, so a larger size is damage.
  file.size = 513;
  assert(!fat_read(&fat, &file, 512, text, 1, &actual));
  file.first_cluster = 0;
  assert(!fat_read(&fat, &file, 0, text, 1, &actual));
}

static void test_directories(void) {
  struct fat fat;
  assert(fat_open(&fat));
  struct fat_file root = {.first_cluster = fat.root_cluster, .is_dir = true};
  char label[FAT_MAX_LABEL];
  assert(fat_label(&fat, label) == FAT_FOUND && strcmp(label, "TEST") == 0);
  struct fat_dirent entry;
  uint64_t position = 0;
  // The label of the disk is not a file.
  assert(fat_readdir(&fat, &root, &position, &entry) == FAT_FOUND);
  assert(strcmp(entry.name, "hello.txt") == 0);
  assert(entry.file.first_cluster == 3 && entry.file.size == 6 &&
         !entry.file.is_dir);
  // After the label, in the first cluster.
  assert(entry.file.entry_offset == fat.data_start + 32);
  assert(fat_readdir(&fat, &root, &position, &entry) == FAT_FOUND);
  assert(strcmp(entry.name, "docs") == 0 && entry.file.is_dir);
  assert(fat_readdir(&fat, &root, &position, &entry) == FAT_NONE);
  assert(fat_readdir(&fat, &root, &position, &entry) == FAT_NONE);

  struct fat_file docs;
  struct fat_file file;
  assert(fat_lookup(&fat, &root, "docs", &docs) == FAT_FOUND && docs.is_dir);
  assert(fat_lookup(&fat, &root, "HELLO.txt", &file) == FAT_FOUND);
  assert(file.first_cluster == 3);
  assert(fat_lookup(&fat, &root, "hello", &file) == FAT_NONE);
  assert(fat_lookup(&fat, &root, "hello.txt2", &file) == FAT_NONE);
  assert(fat_lookup(&fat, &docs, "a LONG näme.txt", &file) == FAT_FOUND);
  char text[6];
  size_t actual;
  assert(fat_read(&fat, &file, 0, text, sizeof(text), &actual));
  assert(actual == 6 && memcmp(text, "hello\n", 6) == 0);
  // It has "." and "..", which are left out.
  position = 0;
  assert(fat_readdir(&fat, &docs, &position, &entry) == FAT_FOUND);
  assert(strcmp(entry.name, "A long näme.txt") == 0);
  assert(fat_readdir(&fat, &docs, &position, &entry) == FAT_NONE);

  // Positions can come from anywhere.
  position = 1;
  assert(fat_readdir(&fat, &root, &position, &entry) == FAT_FAILED);
  position = UINT64_MAX - 31;
  assert(fat_readdir(&fat, &root, &position, &entry) == FAT_FAILED);
  position = 65536;
  assert(fat_readdir(&fat, &root, &position, &entry) == FAT_NONE);
  docs.first_cluster = 0;
  assert(fat_lookup(&fat, &docs, "a", &file) == FAT_FAILED);
}

int main(int argc, char** argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s image\n", argv[0]);
    return 2;
  }
  image = fopen(argv[1], "rb");
  if (image == NULL) {
    perror(argv[1]);
    return 1;
  }
  uint8_t signature[2];
  assert(read_disk(510, signature, sizeof(signature)));
  assert(signature[0] == 0x55 && signature[1] == 0xaa);

  test_open();
  test_read();
  test_directories();

  fclose(image);
  puts("FAT tests passed.");
  return 0;
}
