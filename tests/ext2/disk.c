#include "disk.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fsd/cache.h>
#include "date.h"
#include "ext2.h"

uint8_t* disk;
size_t disk_size;
uint64_t date = DATE;

struct change* changes;
size_t change_count;
static size_t change_room;
bool logging;
size_t writes_left = SIZE_MAX;  // Until the disk fails.
size_t flushes;

uint64_t date_now(void) {
  return date;
}

int cache_read(uint64_t offset, void* out, size_t length) {
  assert(offset <= disk_size && length <= disk_size - offset);
  memcpy(out, disk + offset, length);
  return FSD_SUCCESS;
}

int cache_write(uint64_t offset, const void* data, size_t length) {
  assert(offset <= disk_size && length <= disk_size - offset);
  // Nothing is written across blocks, so each write is one of the disk.
  assert(length != 0 && offset / 4096 == (offset + length - 1) / 4096);
  if (writes_left == 0) {
    return FSD_ERR_IO;
  }
  --writes_left;
  if (logging) {
    if (change_count == change_room) {
      change_room = change_room * 2 + 64;
      changes = realloc(changes, change_room * sizeof(*changes));
      assert(changes != NULL);
    }
    struct change* change = &changes[change_count++];
    *change = (struct change){offset, length, malloc(length), malloc(length)};
    assert(change->before != NULL && change->after != NULL);
    memcpy(change->before, disk + offset, length);
    memcpy(change->after, data, length);
  }
  memcpy(disk + offset, data, length);
  return FSD_SUCCESS;
}

int cache_flush(void) {
  ++flushes;
  return FSD_SUCCESS;
}

void clear_log(void) {
  for (size_t i = 0; i < change_count; ++i) {
    free(changes[i].before);
    free(changes[i].after);
  }
  change_count = 0;
}

char image_path[4096];
size_t checks;

// Problems which are harmless, because e2fsck corrects them without losing anything.
static bool is_harmless(char* line) {
  static const char* const starts[] = {
      "e2fsck ",
      "Pass ",
      "Warning: skipping journal",
      "Fix? no",
      "Free blocks count wrong",
      "Padding ",
  };
  static const char* const parts[] = {
      "was not cleanly unmounted", ": ***** FILE SYSTEM WAS MODIFIED",
      ": ********** WARNING: Filesystem still has errors", " files (", "i_blocks is ",
  };
  if (line[strspn(line, " \n")] == '\0') {
    return true;
  }
  for (size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); ++i) {
    if (strncmp(line, starts[i], strlen(starts[i])) == 0) {
      return true;
    }
  }
  for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
    if (strstr(line, parts[i]) != NULL) {
      return true;
    }
  }
  // Blocks which are marked as used but are not, rather than the opposite.
  const char* differences = "Block bitmap differences: ";
  return strncmp(line, differences, strlen(differences)) == 0 &&
         strchr(line, '+') == NULL;
}

static void store_image(const char* path) {
  int fd = open(path, O_WRONLY | O_CREAT, 0600);
  assert(fd >= 0 && write(fd, disk, disk_size) == (ssize_t)disk_size);
  close(fd);
}

void load_image(void) {
  int fd = open(image_path, O_RDONLY);
  struct stat info;
  assert(fd >= 0 && fstat(fd, &info) == 0);
  disk_size = (size_t)info.st_size;
  free(disk);
  disk = malloc(disk_size);
  assert(disk != NULL && read(fd, disk, disk_size) == (ssize_t)disk_size);
  close(fd);
}

// Returns the output, which stays until the next time.
static char* run_e2fsck(const char* options, int* status) {
  static char lines[1 << 16];
  char command[5000];
  snprintf(command, sizeof(command), "e2fsck %s '%s' 2>/dev/null", options,
           image_path);
  FILE* output = popen(command, "r");
  assert(output != NULL);
  size_t used = fread(lines, 1, sizeof(lines) - 1, output);
  lines[used] = '\0';
  *status = pclose(output);
  assert(WIFEXITED(*status));
  *status = WEXITSTATUS(*status);
  ++checks;
  return lines;
}

void check_image(bool must_be_clean) {
  int status;
  store_image(image_path);
  char* lines = run_e2fsck("-fn", &status);
  if (must_be_clean && status != 0) {
    printf("%s", lines);
    abort();
  }
  for (char* line = strtok(lines, "\n"); line != NULL;
       line = strtok(NULL, "\n")) {
    if (!is_harmless(line)) {
      printf("e2fsck found: %s\n(image is %s)\n", line, image_path);
      abort();
    }
  }
}

bool repair_image(bool allow_help) {
  int status;
  store_image(image_path);
  // Something is used which is not marked so. It could have been used twice.
  char* lines = run_e2fsck("-fn", &status);
  for (char* line = strtok(lines, "\n"); line != NULL;
       line = strtok(NULL, "\n")) {
    if (strstr(line, "bitmap differences") != NULL && strchr(line, '+') != NULL) {
      printf("e2fsck found: %s\n(image is %s)\n", line, image_path);
      abort();
    }
  }
  lines = run_e2fsck("-fp", &status);
  bool helped = status > 1 && allow_help;
  if (helped) {
    lines = run_e2fsck("-fy", &status);
  }
  if (status > 1) {
    printf("%s", lines);
    abort();
  }
  load_image();
  return helped;
}
