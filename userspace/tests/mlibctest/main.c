#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "check.h"

// Programs built with mlibc, run from the shell with an ext2 disk.

static int constructed;
static jmp_buf jump;
static volatile sig_atomic_t signalled;

__attribute__((constructor)) static void construct(void) { constructed = 7; }

static void at_exit(void) { printf("atexit\n"); }

static int compare(const void* left, const void* right) {
  double a = *(const double*)left;
  double b = *(const double*)right;
  return (a > b) - (a < b);
}

static void handle(int sig) { signalled = sig; }

static void test_memory(void) {
  static char* blocks[500];
  for (size_t round = 0; round < 4; round++) {
    for (size_t i = 0; i < 500; i++) {
      size_t size = (i * 7919 + round * 31) % 20000 + 1;
      blocks[i] = realloc(blocks[i], size);
      CHECK(blocks[i] != NULL);
      memset(blocks[i], (int)i, size);
    }
  }
  for (size_t i = 0; i < 500; i++) {
    CHECK(blocks[i][0] == (char)i);
    free(blocks[i]);
  }
  char* large = calloc(1, 4 * 1024 * 1024);
  CHECK(large != NULL && large[4 * 1024 * 1024 - 1] == 0);
  free(large);

  errno = 0;
  void* volatile too_large = malloc((size_t)1 << 50);
  CHECK(too_large == NULL && errno == ENOMEM);
  for (size_t alignment = 32; alignment <= 1 << 20; alignment *= 4) {
    void* aligned;
    CHECK(posix_memalign(&aligned, alignment, 100) == 0);
    CHECK((uintptr_t)aligned % alignment == 0);
    free(aligned);
  }
  // More than the machine has, if anything stayed.
  for (size_t i = 0; i < 200; i++) {
    char* block = malloc((size_t)8 << 20);
    CHECK(block != NULL);
    block[i] = 1;
    free(block);
  }

  char* mapped = mmap(NULL, 10000, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(mapped != MAP_FAILED && mapped[9999] == 0);
  mapped[9999] = 1;
  CHECK(munmap(mapped, 10000) == 0);
}

static void test_library(void) {
  CHECK(constructed == 7);
  double values[] = {3.5, -1, 2.25, 100, 0};
  qsort(values, 5, sizeof(values[0]), compare);
  CHECK(values[0] == -1 && values[2] == 2.25 && values[4] == 100);

  volatile double kept = 1.5;
  if (setjmp(jump) == 0) {
    kept = 2.5;
    longjmp(jump, 1);
  }
  CHECK(kept == 2.5);
  // The kernel ends programs which jump to a function without a landing pad.
  int (*volatile get_round)(void) = fegetround;
  void (*volatile jump_back)(jmp_buf, int) = longjmp;
  CHECK(get_round() == FE_TONEAREST);
  int value = setjmp(jump);
  if (value == 0) {
    jump_back(jump, 3);
  }
  CHECK(value == 3);

  char* end;
  CHECK(strtod("-2.5e3x", &end) == -2500 && *end == 'x');
  // Exact, and with more digits than fit in an integer.
  char number[400];
  snprintf(number, sizeof(number), "%.17g %.0f %g %a", 123456789.125, 1e22,
           5e-324, 0.1);
  CHECK(strcmp(number, "123456789.125 10000000000000000000000 4.94066e-324 "
                       "0x1.999999999999ap-4") == 0);
  CHECK(snprintf(number, sizeof(number), "%.0f", 1e300) == 301);
  CHECK(strtod(number, NULL) == 1e300);
  CHECK(strtod("9223372036854775808", NULL) == 0x1p63);
  CHECK(strtod("1.7976931348623157e308", NULL) == __DBL_MAX__);
  errno = 0;
  CHECK(strtod("1e999", NULL) == HUGE_VAL && errno == ERANGE);
  CHECK(strtod("0x", &end) == 0 && *end == 'x');
  snprintf(number, sizeof(number), "%-8p|%5c|%-4c|%Lf", (void*)0x1234, 'a', 'b',
           1.25L);
  CHECK(strcmp(number, "0x1234  |    a|b   |1.250000") == 0);
  CHECK(fabs(sin(1) - 0.8414709848078965) < 1e-15);

  CHECK(signal(SIGUSR1, handle) == SIG_DFL);
  CHECK(raise(SIGUSR1) == 0 && signalled == SIGUSR1);
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGUSR1);
  signalled = 0;
  CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
  CHECK(raise(SIGUSR1) == 0 && signalled == 0);
  CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0 && signalled == SIGUSR1);
}

static void test_time(void) {
  struct timespec start, end;
  struct timespec wait = {.tv_sec = 0, .tv_nsec = 30 * 1000 * 1000};
  CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
  CHECK(nanosleep(&wait, NULL) == 0);
  CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
  double passed = (double)(end.tv_sec - start.tv_sec) +
                  (double)(end.tv_nsec - start.tv_nsec) / 1e9;
  CHECK(passed >= 0.03 && passed < 5);
  // The timer of QEMU runs at 10 MHz.
  CHECK(clock_getres(CLOCK_MONOTONIC, &wait) == 0);
  CHECK(wait.tv_sec == 0 && wait.tv_nsec == 100);
}

// The disk is that of tests/system/shell/test_shell.py, and this runs in its root.
// Needs a disk which can be written to.
static void test_names(void) {
  char text[10] = "";
  CHECK(mkdir("made", 0777) == 0);
  CHECK(mkdir("made", 0777) == -1 && errno == EEXIST);
  CHECK(mkdir("/", 0777) == -1 && errno == EEXIST);
  CHECK(mkdir("missing/x", 0777) == -1 && errno == ENOENT);
  CHECK(chdir("made") == 0);
  int file = open("a", O_RDWR | O_CREAT | O_EXCL, 0666);
  CHECK(file >= 0 && write(file, "kept", 4) == 4);
  // This may not empty the file before it fails.
  CHECK(open("a", O_WRONLY | O_CREAT | O_EXCL | O_TRUNC, 0666) == -1 &&
        errno == EEXIST);
  struct stat info;
  CHECK(stat("../made/a", &info) == 0 && info.st_size == 4 &&
        S_ISREG(info.st_mode));
  CHECK(rmdir("/made") == -1 && errno == ENOTEMPTY);
  CHECK(rmdir("a") == -1 && errno == ENOTDIR);
  CHECK(unlink("/made") == -1 && errno == EISDIR);
  CHECK(unlink("b") == -1 && errno == ENOENT);
  CHECK(rmdir("/") == -1 && errno == EBUSY);

  // An open file can still be used after it was removed, and is a different one from
  // the next with that name.
  CHECK(unlink("a") == 0);
  CHECK(open("a", O_RDONLY) == -1 && errno == ENOENT);
  int other = open("a", O_RDWR | O_CREAT, 0666);
  CHECK(other >= 0 && write(other, "other", 5) == 5);
  CHECK(write(file, "!", 1) == 1);
  CHECK(pread(file, text, sizeof(text), 0) == 5 &&
        memcmp(text, "kept!", 5) == 0);
  close(file);
  CHECK(pread(other, text, sizeof(text), 0) == 5 &&
        memcmp(text, "other", 5) == 0);
  close(other);

  // The usual way to replace a file, which others have open.
  other = open("a", O_RDONLY);
  file = open("a.new", O_WRONLY | O_CREAT | O_EXCL, 0666);
  CHECK(write(file, "newer", 5) == 5 && fsync(file) == 0);
  CHECK(rename("a.new", "a") == 0);
  CHECK(pread(other, text, 5, 0) == 5 && memcmp(text, "other", 5) == 0);
  close(other);
  close(file);
  CHECK(open("a.new", O_RDONLY) == -1 && errno == ENOENT);
  other = open("a", O_RDONLY);
  CHECK(pread(other, text, 5, 0) == 5 && memcmp(text, "newer", 5) == 0);
  close(other);
  CHECK(mkdir("b", 0777) == 0 && mkdir("c", 0777) == 0);
  CHECK(rename("a", "b") == -1 && errno == EISDIR);
  CHECK(rename("b", "a") == -1 && errno == ENOTDIR);
  CHECK(rename("b", "b/x") == -1 && errno == EINVAL);
  CHECK(rename("x", "y") == -1 && errno == ENOENT);
  CHECK(rename("a", "b/a") == 0);
  CHECK(rename("c", "b") == -1 && errno == ENOTEMPTY);
  CHECK(rename("b", "c") == 0 && rename("c/a", "a") == 0 && rmdir("c") == 0);
  CHECK(rename("/", "a") == -1 && errno == EBUSY);
  sync();

  // Remove everything while listing it.
  for (int i = 0; i < 60; ++i) {
    char name[80];
    snprintf(name, sizeof(name), "%060d", i);
    other = open(name, O_WRONLY | O_CREAT, 0666);
    CHECK(other >= 0);
    close(other);
  }
  DIR* directory = opendir(".");
  CHECK(directory != NULL);
  int count = 0;
  for (struct dirent* entry; (entry = readdir(directory)) != NULL;) {
    if (entry->d_name[0] != '.') {
      CHECK(remove(entry->d_name) == 0);
      ++count;
    }
  }
  closedir(directory);
  CHECK(count == 61);
  CHECK(chdir("/") == 0 && remove("made") == 0);
  CHECK(chdir("made") == -1 && errno == ENOENT);
}

static void test_files(void) {
  char text[64];
  char path[256];
  FILE* file = fopen("docs/note", "r");
  CHECK(file != NULL);
  CHECK(fgets(text, sizeof(text), file) != NULL);
  CHECK(strcmp(text, "a note\n") == 0);
  CHECK(fgets(text, sizeof(text), file) == NULL && feof(file));
  CHECK(fseek(file, 2, SEEK_SET) == 0 && fgetc(file) == 'n');
  CHECK(fclose(file) == 0);

  // Larger than the buffers.
  file = fopen("/docs/../docs/./long", "r");
  CHECK(file != NULL);
  int lines = 0;
  int number;
  double value;
  while (fscanf(file, "%d %lf", &number, &value) == 2) {
    CHECK(number == lines && value >= 0 && value < 1);
    lines++;
  }
  CHECK(lines == 4000);
  long size = ftell(file);
  fclose(file);

  struct stat info;
  CHECK(stat("docs/long", &info) == 0 && S_ISREG(info.st_mode));
  CHECK(info.st_size == size);
  CHECK(stat("docs", &info) == 0 && S_ISDIR(info.st_mode));
  CHECK(fstat(0, &info) == 0 && S_ISCHR(info.st_mode) && isatty(0));

  errno = 0;
  CHECK(fopen("missing", "r") == NULL && errno == ENOENT);
  CHECK(fopen("docs/note/x", "r") == NULL && errno == ENOTDIR);
  CHECK(fopen("docs/new", "w") == NULL && errno == EROFS);
  CHECK(open("docs/note", O_WRONLY) == -1 && errno == EROFS);
  CHECK(read(77, text, 1) == -1 && errno == EBADF);
  CHECK(close(77) == -1 && errno == EBADF);

  // Descriptors which share an offset.
  int first = open("docs/note", O_RDONLY);
  CHECK(first == 3);
  int second = dup(first);
  CHECK(second == 4 && !isatty(second));
  CHECK(read(first, text, 2) == 2 && read(second, text, 4) == 4);
  CHECK(memcmp(text, "note", 4) == 0);
  CHECK(pread(first, text, 1, 0) == 1 && text[0] == 'a');
  CHECK(close(first) == 0 && lseek(second, 0, SEEK_END) == 7);
  CHECK(dup2(second, 9) == 9 && close(second) == 0 && close(9) == 0);

  int descriptor = open("docs/long", O_RDONLY);
  char* mapped = mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, descriptor, 0);
  CHECK(mapped != MAP_FAILED && memcmp(mapped, "0 0.", 4) == 0);
  CHECK(mapped[size - 1] == '\n' && munmap(mapped, (size_t)size) == 0);
  close(descriptor);

  CHECK(chdir("docs") == 0);
  CHECK(getcwd(path, sizeof(path)) != NULL && strcmp(path, "/docs") == 0);
  DIR* directory = opendir(".");
  CHECK(directory != NULL);
  _Bool found_note = 0;
  _Bool found_space = 0;
  for (struct dirent* entry; (entry = readdir(directory)) != NULL;) {
    found_note |= strcmp(entry->d_name, "note") == 0 && entry->d_type == DT_REG;
    found_space |=
        strcmp(entry->d_name, "with space") == 0 && entry->d_type == DT_DIR;
  }
  CHECK(found_note && found_space);
  closedir(directory);
  CHECK(access("note", R_OK) == 0 && chdir("..") == 0);
  CHECK(getcwd(path, sizeof(path)) != NULL && strcmp(path, "/") == 0);
}

// Needs a second disk, and that no disk has a directory called mnt.
static void test_mounts(void) {
  struct stat root, mnt, disk;
  CHECK(stat("/", &root) == 0 && stat("/mnt", &mnt) == 0);
  CHECK(stat("/mnt/disk1", &disk) == 0);
  CHECK(S_ISDIR(mnt.st_mode) && root.st_dev != disk.st_dev);
  int fd = open("/mnt", O_RDONLY | O_DIRECTORY);
  CHECK(fd >= 0 && fstat(fd, &mnt) == 0 && S_ISDIR(mnt.st_mode));
  CHECK(fsync(fd) == 0 && close(fd) == 0);
  CHECK(open("/mnt", O_WRONLY) == -1 && errno == EISDIR);
  DIR* directory = opendir("/mnt");
  CHECK(directory != NULL);
  int found = 0;
  for (struct dirent* entry; (entry = readdir(directory)) != NULL;) {
    found += strcmp(entry->d_name, "disk1") == 0 ? 1 : 100;
  }
  CHECK(found == 1 && closedir(directory) == 0);
  char path[100];
  CHECK(chdir("/mnt") == 0 && getcwd(path, sizeof(path)) != NULL);
  CHECK(strcmp(path, "/mnt") == 0 && access("disk1", F_OK) == 0);
  sync();
}

int main(int argc, char** argv) {
  if (argc == 1) {
    test_library();
    test_memory();
    test_time();
    test_files();
    test_threads();
    atexit(at_exit);
    printf("mlibc works: pi is %.5f, %s\n", acos(-1), "and this is buffered");
    return 0;
  }
  if (strcmp(argv[1], "args") == 0) {
    for (int i = 0; i <= argc; i++) {
      printf("%d: %s\n", i, argv[i] ? argv[i] : "end");
    }
    return 3;
  }
  if (strcmp(argv[1], "input") == 0) {
    char line[100];
    while (fgets(line, sizeof(line), stdin) != NULL) {
      printf("got %zu: %s", strlen(line), line);
    }
    printf("end\n");
    return 0;
  }
  if (strcmp(argv[1], "hoard") == 0) {
    // Take all memory, and keep it until this is stopped.
    size_t total = 0;
    for (size_t size = (size_t)16 << 20; size >= 4096; size /= 2) {
      // Volatile, as compilers can leave out memory which is not used.
      for (char* volatile block; (block = malloc(size)) != NULL;
           total += size) {
        block[size - 1] = 1;
      }
    }
    // Including the last page, which malloc may be unable to use.
    while (mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                -1, 0) != MAP_FAILED) {
    }
    printf("%s\n", total > (size_t)256 << 20 ? "hoarded" : "too little");
    getchar();
    return 0;
  }
  if (strcmp(argv[1], "names") == 0) {
    test_names();
    printf("names work\n");
    return 0;
  }
  if (strcmp(argv[1], "mounts") == 0) {
    test_mounts();
    printf("mounts work\n");
    return 0;
  }
  if (strcmp(argv[1], "abort") == 0) {
    abort();
  }
  return 1;
}
