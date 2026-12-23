/* Host test of libnamespace. Run from the repository root:
 cc -std=gnu11 -g -O2 -Wall -Wextra -Werror \
 -fsanitize=undefined -fsanitize-undefined-trap-on-error \
 -Iuserspace/libs/libnamespace/include tests/namespace/namespace_test.c \
 userspace/libs/libnamespace/src/namespace.c \
 -o /tmp/namespace_test && /tmp/namespace_test
 */
#include <namespace/namespace.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

static void check(const struct namespace_entry* entries, size_t count,
                  const char* path, const struct namespace_entry* expected,
                  const char* expected_rest) {
  const char* rest = NULL;
  const struct namespace_table table = {entries, count};
  const struct namespace_entry* entry = namespace_find(&table, path, &rest);
  // Comparing addresses also shows that it is not a copy.
  if (entry != expected ||
      (entry != NULL && strcmp(rest, expected_rest) != 0)) {
    fprintf(stderr, "%s: found %s with rest %s\n", path,
            entry != NULL ? entry->path : "nothing",
            entry != NULL ? rest : "unset");
    exit(1);
  }
}

int main(void) {
  // Longer paths are neither first nor last, as the order must not matter.
  const struct namespace_entry nested[] = {
      {"/", 11}, {"/mnt/usb", 14}, {"/mnt", 12}};
  check(nested, COUNT(nested), "/", &nested[0], "/");
  check(nested, COUNT(nested), "/notes.txt", &nested[0], "/notes.txt");
  check(nested, COUNT(nested), "/mnt", &nested[2], "/");
  check(nested, COUNT(nested), "/mnt/usb", &nested[1], "/");
  check(nested, COUNT(nested), "/mnt/usb/", &nested[1], "/");
  check(nested, COUNT(nested), "/mnt/usb/a/b", &nested[1], "/a/b");
  // These names only start in the same way.
  check(nested, COUNT(nested), "/mnt/usb2/a", &nested[2], "/usb2/a");
  check(nested, COUNT(nested), "/mnt/us", &nested[2], "/us");
  check(nested, COUNT(nested), "/mn", &nested[0], "/mn");

  const struct namespace_entry root_last[] = {{"/mnt/usb", 14}, {"/", 11}};
  check(root_last, COUNT(root_last), "/mnt/usb/a", &root_last[0], "/a");
  check(root_last, COUNT(root_last), "/mnt/usb2", &root_last[1], "/mnt/usb2");

  const struct namespace_entry no_root[] = {{"/data", 15}};
  check(no_root, COUNT(no_root), "/data/a", &no_root[0], "/a");
  check(no_root, COUNT(no_root), "/other", NULL, NULL);
  check(no_root, COUNT(no_root), "/", NULL, NULL);
  check(NULL, 0, "/data", NULL, NULL);
  puts("Namespace tests passed.");
  return 0;
}
